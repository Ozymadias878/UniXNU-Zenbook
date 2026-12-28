// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14SoundGraph.h"
#include "A14SoundRing.h"
#include <stdint.h>

// The sound of a screen at the HDMI socket, as a sound output of its own beside the speakers: they do not know of each other. The audio processor hands
// the samples to the DisplayPort controller, which sends them along with the picture (A14HdmiLink.h). Nothing is set up before macOS plays to it for the
// first time. One thread calls next(), which owns everything here but wanted, offered and the ring's writing side.
//
// Io: clean(at, bytes) and say(format, ...), as in A14SoundPlayer.h.
namespace a14 {

template<class Io>
class HdmiSound {
    using G = SoundGraph;
    static constexpr uint32_t kKeepMs = 3000, kStuckMs = 2000;
    Io &io;
    uint32_t *const pieces;
    G graph;
    uint32_t wantedMs = 0, movedMs = 0, moved = ~0u, runs = 0;

    __attribute__((noinline, cold)) void show(const char *what) {
        if (runs <= 20) io.say("A14 HDMI sound: %s, run %u, step %u status=%x, pieces=%u of %u gaps=%u dropped=%u\n", what, runs, graph.step, graph.failed,
                               graph.played, graph.queued, ring.gaps, ring.dropped);
    }
    void lanesOff() {
        if (on && lanes) (void)lanes(false);
        __atomic_store_n(&on, 0u, __ATOMIC_RELEASE);
    }
public:
    SoundRing ring;
    uint32_t wanted = 0, playing = 0, broken = 0;               // macOS wants to play; samples are taken; it does not work
    const uint32_t *offered = nullptr;                          // a screen takes sound
    uint32_t on = 0;                                            // the screen's side is on: its link must stay until this is 0
    bool (*lanes)(bool) = nullptr;                              // turns the DisplayPort controller's side on and off; false when there is no link

    HdmiSound(Io &i, uint64_t address, uint32_t *at, uint32_t *samples) : io(i), pieces(at), graph(address, sound::kPlayHdmi), ring(samples) {}
    bool answer(const uint32_t *in, uint32_t words) { return graph.answer(in, words); }
    bool busy() const { return on || __atomic_load_n(&wanted, __ATOMIC_RELAXED); }

    // The next message to the audio processor, or 0.
    uint32_t next(uint32_t ms, uint32_t *out) {
        if (broken) return 0;
        const bool there = offered && __atomic_load_n(offered, __ATOMIC_ACQUIRE), now = there && __atomic_load_n(&wanted, __ATOMIC_ACQUIRE);
        if (now) wantedMs = ms;
        const uint32_t place = graph.step << 24 ^ graph.played;
        if (moved != place || graph.queued == graph.played) {
            moved = place;
            movedMs = ms;
        }
        if (graph.failed || (graph.step == G::kRunning && ms - movedMs > kStuckMs)) {
            show("broke");
            __atomic_store_n(&playing, 0u, __ATOMIC_RELEASE);
            lanesOff();
            __atomic_store_n(&broken, 1u, __ATOMIC_RELEASE);
            return 0;
        }
        if (graph.step <= G::kUp && !on && !now) return 0;
        if (graph.step == G::kUp) {
            // Here after a stop, or for a start.
            if (on && stopping) {
                stopping = false;
                lanesOff();
                return 0;
            }
            if (!on) {
                // First `on`, then another look at `offered`: whoever takes the screen away does it the other way round.
                __atomic_store_n(&on, 1u, __ATOMIC_SEQ_CST);
                if (!__atomic_load_n(offered, __ATOMIC_SEQ_CST) || !lanes || !lanes(true)) {
                    __atomic_store_n(&on, 0u, __ATOMIC_RELEASE);
                    return 0;
                }
                ++runs;
                ring.clear();
            }
        }
        if (graph.step != G::kRunning) return graph.next(ms, out);
        if (!there || ms - wantedMs > kKeepMs) {
            show(there ? "rests" : "stops, the screen goes");
            __atomic_store_n(&playing, 0u, __ATOMIC_RELEASE);
            stopping = true;
            graph.stop();
            return graph.next(ms, out);
        }
        if (!playing) {
            show("runs");
            __atomic_store_n(&playing, 1u, __ATOMIC_RELEASE);
        }
        uint32_t *to = pieces + graph.queued % G::kPieces * G::kPieceFrames;
        if (!graph.wantsPiece() || !ring.take(to, G::kPieceFrames, graph.queued == graph.played)) return 0;
        io.clean(to, G::kPieceBytes);
        return graph.piece(out);
    }
private:
    bool stopping = false;
};

}  // namespace a14
