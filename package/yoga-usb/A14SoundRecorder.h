// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14Headphones.h"
#include "A14Mics.h"
#include "A14SoundGraph.h"
#include "A14SoundRing.h"
#include <stdint.h>

// Passes on what the built-in microphones hear, or a headset's while one is plugged in, while someone wants it, and only then are they on. One thread calls next() and answer(),
// which own everything here but wanted and the ring's reading side. Of what they hear, only how loud it was gets into the log.
//
// Io: as in A14Speakers.h, and flush(at, bytes), which makes the next look at memory see what the audio processor wrote, and say(format, ...).
namespace a14 {

template<class Io>
class SoundRecorder {
    using G = SoundGraph;
    static constexpr uint32_t kStuckMs = 2000, kSettle = 14400;  // frames before it counts how loud it is: the first ones are noise
    Io &io;
    Mics<Io> mics;
    uint32_t *const pieces[2];
    G graphs[2];
    uint32_t place = ~0u, movedMs = 0, sinceMs = 0, runs = 0, frames = 0;
    int peak[2] = {};
    bool on = false, ear = false, noEar = false, muted = false;  // on; the headset's; that one does not work; not to be heard yet

    __attribute__((noinline, cold)) void show(const char *what, uint32_t ms) {
        if (runs <= 20) io.say("A14 audio: %s, headset=%u, run %u, step %u status=%x, %u frames in %u ms, loudest left=%d right=%d of 32768, gaps=%u dropped=%u\n",
                               what, unsigned(ear), runs, graph().step, graph().failed, frames, ms - sinceMs, peak[0], peak[1], ring.gaps, ring.dropped);
        if (on && !ear && !peak[0] && !peak[1] && runs <= 20)
            io.say("A14 audio: microphones silent, supply=%x clock=%x data high %u of 64, path=%x %x pins=%x %x\n", jack ? jack->get(0x3022) : -1,
                   io.read(kVoice, 0x84), mics.high(), io.read(kVoice, 0x400), io.read(kVoice, 0x404), io.read(kPins, 0x6000), io.read(kPins, 0x7000));
    }
    void quiet() {
        __atomic_store_n(&recording, 0u, __ATOMIC_RELEASE);
        if (on && ear) jack->unlisten();
        else if (on) {
            mics.stop();
            if (jack) jack->supply(false);
        }
        on = false;
    }
    __attribute__((noinline, cold)) void fail(uint32_t ms) {
        show("microphones broke", ms);
        quiet();
        if (ear) noEar = true, ear = false;  // the built-in ones are still there
        else __atomic_store_n(&broken, 1u, __ATOMIC_RELEASE);
    }
public:
    Headphones<Io> *jack = nullptr;                  // once it is found
    SoundRing ring;
    uint32_t wanted = 0, recording = 0, broken = 0;  // macOS wants to record; samples arrive; there will be none
    uint32_t cycle = 512;                            // frames that macOS takes at once

    // address: of kPieces pieces, which are at `at` for us; the same again for the headset. samples: SoundRing's.
    SoundRecorder(Io &i, uint64_t address, uint32_t *at, uint64_t address2, uint32_t *at2, uint32_t *samples)
        : io(i), mics(i), pieces{at, at2}, graphs{G(address, sound::kRecord), G(address2, sound::kRecordEar)}, ring(samples) {}
    G &graph() { return graphs[ear]; }
    bool busy() const { return on || __atomic_load_n(&wanted, __ATOMIC_RELAXED); }

    // The next message to the audio processor, or 0.
    uint32_t next(uint32_t ms, uint32_t *out) {
        if (broken) return 0;
        const bool wish = jack && jack->mic && !noEar;
        if (!on && graph().step == G::kUp) ear = wish;  // the other way is set up when it is needed first
        G &graph = this->graph();
        const bool now = __atomic_load_n(&wanted, __ATOMIC_ACQUIRE);
        const uint32_t here = uint32_t(ear) << 31 ^ graph.step << 24 ^ graph.played;
        if (place != here) {
            place = here;
            movedMs = ms;
        }
        if (graph.failed || (graph.step == G::kRunning && ms - movedMs > kStuckMs)) {
            fail(ms);
            return 0;
        }
        if (graph.step == G::kUp && !on) {
            if (!now) return 0;
            ++runs;
            frames = 0;
            peak[0] = peak[1] = 0;
            sinceMs = ms;
            on = true;
            muted = ear;
            if (!ear) {
                if (jack) jack->supply(true);
                mics.start();
            } else if (!jack->listen()) {
                fail(ms);
                return 0;
            }
        }
        if (graph.step != G::kRunning) return graph.next(ms, out);
        if (muted && ms - sinceMs >= 100) {
            muted = false;
            jack->unmute();
        }
        if (!now || ear != wish) {
            show(now ? "microphones move" : "microphones rest", ms);
            quiet();
            graph.stop();
            return graph.next(ms, out);
        }
        if (!graph.wantsPiece()) return 0;
        io.flush(pieces[ear] + graph.queued % G::kPieces * G::kPieceFrames, G::kPieceBytes);
        return graph.piece(out);
    }
    // Takes one packet. True when it was meant for this.
    bool answer(const uint32_t *in, uint32_t words) {
        G &graph = this->graph();
        const uint32_t before = graph.played;
        if (!graph.answer(in, words)) return false;
        if (graph.step != G::kRunning || graph.played != before + 1 || !graph.filled) return true;
        // The processor fills a piece with whole portions of its own, and may leave some of it as it was.
        const uint32_t *piece = pieces[ear] + before % G::kPieces * G::kPieceFrames, n = graph.filled / 4;
        io.flush(piece, G::kPieceBytes);
        for (uint32_t i = 0; i < 2 * n; ++i) {
            const int v = int16_t(piece[i / 2] >> 16 * (i % 2)), size = v < 0 ? -v : v;
            if (frames >= kSettle && size > peak[i % 2]) peak[i % 2] = size;
        }
        ring.write(piece, n, __atomic_load_n(&cycle, __ATOMIC_RELAXED));
        frames += n;
        __atomic_store_n(&recording, 1u, __ATOMIC_RELEASE);
        return true;
    }
};

}  // namespace a14
