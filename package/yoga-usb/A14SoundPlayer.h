// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14Headphones.h"
#include "A14SoundGraph.h"
#include "A14SoundRing.h"
#include "A14Speakers.h"
#include <stdint.h>

// Passes macOS's sound on to the speakers, or to the headphones while some are plugged in. It turns their power stages on when macOS
// starts to play, and off a while after it stopped. Each of the two has a way of its own through the audio processor, and one runs at a time. One thread calls next(), which owns everything here but wanted, asked and the ring's writing side.
//
// Io: as in A14Speakers.h, and clean(at, bytes), which writes memory out for the audio processor, and say(format, ...).
namespace a14 {

template<class Io>
class SoundPlayer {
    using G = SoundGraph;
    static constexpr uint32_t kKeepMs = 3000, kStuckMs = 2000;
    Io &io;
    Speakers<Io> speakers;
    uint32_t *const pieces[2];
    G graphs[2];
    uint32_t wantedMs = 0, movedMs = 0, moved = ~0u, runs = 0;
    int level = 0;
    bool on = false, ear = false, noEar = false;  // it plays; on the headphones; those do not work

    __attribute__((noinline, cold)) void show(const char *what) {
        if (runs > 20) return;
        int is[2][5] = {};
        if (on && !ear) for (uint32_t i = 0; i < 2; ++i) speakers.how(i, is[i]);
        if (on && ear) for (uint32_t i = 0; i < 2; ++i) is[i][0] = jack->get(0x3008 + i), is[i][1] = jack->get(0x3465 + i);
        io.say("A14 audio: %s, headphones=%u, run %u, step %u status=%x, left=%x %x right=%x %x bus=%x, pieces=%u of %u gaps=%u dropped=%u level=%d "
               "bus starts=%u\n", what, unsigned(ear), runs, graph().step, graph().failed, is[0][0], is[0][1], is[1][0], is[1][1], !on ? 0 : ear ? jack->receive.troubles() : speakers.wire.troubles(),
               graph().played, graph().queued, ring.gaps, ring.dropped, level, speakers.wire.starts);
    }
    __attribute__((noinline, cold)) bool wake() {
        level = __atomic_load_n(&asked, __ATOMIC_RELAXED);
        const bool good = ear ? jack->ready() && jack->play(level) : speakers.ready() && speakers.play(level + kLoudest);
        ring.clear();
        return good;
    }
    void quiet() {
        __atomic_store_n(&playing, 0u, __ATOMIC_RELEASE);
        if (on && ear) jack->stop();
        else if (on) speakers.stop();
        on = false;
    }
    void fail(const char *what) {
        show(what);
        if (ear) {  // the speakers are still there
            on = true;  // whatever came on goes off
            quiet();
            noEar = true;
            ear = false;
            return;
        }
        quiet();
        if (runs) speakers.off();
        __atomic_store_n(&broken, 1u, __ATOMIC_RELEASE);
    }
public:
    SoundRing ring;
    Headphones<Io> *jack = nullptr;                // once they are found
    uint32_t wanted = 0, playing = 0, broken = 0;  // macOS wants to play; its samples are taken; there will be no sound
    int asked = -60;                               // dB, 0 is the loudest that Linux allows

    // address: of kPieces pieces, which are at `at` for us; the same again for the headphones. samples: SoundRing's.
    SoundPlayer(Io &i, uint64_t address, uint32_t *at, uint64_t address2, uint32_t *at2, uint32_t *samples)
        : io(i), speakers(i), pieces{at, at2}, graphs{G(address), G(address2, sound::kPlayEar)}, ring(samples) {}
    G &graph() { return graphs[ear]; }
    bool ears() const { return __atomic_load_n(&ear, __ATOMIC_RELAXED); }
    bool busy() const { return on || __atomic_load_n(&wanted, __ATOMIC_RELAXED); }

    // The next message to the audio processor, or 0.
    uint32_t next(uint32_t ms, uint32_t *out) {
        if (broken) return 0;
        const bool wish = jack && jack->plugged && !noEar;
        if (!on && graph().step == G::kUp) ear = wish;  // the other way is set up when it is needed first
        G &graph = this->graph();
        const bool now = __atomic_load_n(&wanted, __ATOMIC_ACQUIRE);
        if (now) wantedMs = ms;
        const uint32_t place = uint32_t(ear) << 31 ^ graph.step << 24 ^ graph.played;
        if (moved != place || graph.queued == graph.played) {
            moved = place;
            movedMs = ms;
        }
        if (graph.failed || (graph.step == G::kRunning && ms - movedMs > kStuckMs)) {
            fail("sound broke");
            return 0;
        }
        if (graph.step == G::kUp && !on) {
            if (!now) return 0;
            ++runs;
            // The amplifiers come first, as in Linux: they would play the start of a stream as a click.
            if (!(on = wake())) {
                fail("no amplifiers");
                return 0;
            }
        }
        if (graph.step != G::kRunning) return graph.next(ms, out);
        if (!playing) {
            show("sound runs");
            __atomic_store_n(&playing, 1u, __ATOMIC_RELEASE);
        }
        if (ear != wish || ms - wantedMs > kKeepMs) {
            show(ear != wish ? "sound moves" : "sound rests");
            quiet();
            graph.stop();
            return graph.next(ms, out);
        }
        const int loud = __atomic_load_n(&asked, __ATOMIC_RELAXED);
        if (level != loud) {
            level = loud;
            if (ear) jack->volume(level);
            else speakers.volume(level + kLoudest);
        }
        uint32_t *to = pieces[ear] + graph.queued % G::kPieces * G::kPieceFrames;
        if (!graph.wantsPiece() || !ring.take(to, G::kPieceFrames, graph.queued == graph.played)) return 0;
        io.clean(to, G::kPieceBytes);
        return graph.piece(out);
    }
};

}  // namespace a14
