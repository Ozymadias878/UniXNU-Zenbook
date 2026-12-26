// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The samples between macOS and the audio processor: 48 kHz, 16 bits, left and right by turns. One thread writes, another one takes.
// Both sides run from the same crystal, so what is in here stays the same once it flows. How much that is decides how late a thread may
// be, and how long a sound takes to come out.
namespace a14 {

class SoundRing {
public:
    static constexpr uint32_t kFrames = 16384, kSpare = 1440;  // 30 ms on top of what macOS hands over at once
    uint32_t gaps = 0, dropped = 0;                            // for the log: times it ran dry, frames that found no room or came too much

    explicit SoundRing(uint32_t *memory) : at(memory) {}       // kFrames, one frame each
    uint32_t count() const { return __atomic_load_n(&in, __ATOMIC_ACQUIRE) - __atomic_load_n(&out, __ATOMIC_ACQUIRE); }

    // cycle: the frames that macOS hands over at once, of which these are a part.
    void write(const uint32_t *frames, uint32_t n, uint32_t cycle) {
        const uint32_t from = in, room = kFrames - (from - __atomic_load_n(&out, __ATOMIC_ACQUIRE));
        __atomic_store_n(&least, (cycle < kFrames / 4 ? cycle : kFrames / 4) + kSpare, __ATOMIC_RELAXED);
        if (n > room) {
            __atomic_fetch_add(&dropped, n - room, __ATOMIC_RELAXED);
            n = room;
        }
        for (uint32_t i = 0; i < n; ++i) at[(from + i) % kFrames] = frames[i];
        __atomic_store_n(&in, from + n, __ATOMIC_RELEASE);
    }
    // A piece of n frames, or nothing yet. empty: the audio processor has nothing left to play.
    bool take(uint32_t *frames, uint32_t n, bool empty) {
        uint32_t here = count();
        const uint32_t start = __atomic_load_n(&least, __ATOMIC_RELAXED);
        if (here < n && empty && flows) {
            flows = false;
            ++gaps;
        }
        if (!flows && here < start) return false;
        flows = true;
        if (here < n) return false;
        if (here > start + 4 * kSpare) {  // it fell behind: go on with the newest
            __atomic_fetch_add(&dropped, here - start, __ATOMIC_RELAXED);
            __atomic_store_n(&out, out + (here - start), __ATOMIC_RELEASE);
        }
        for (uint32_t i = 0; i < n; ++i) frames[i] = at[(out + i) % kFrames];
        __atomic_store_n(&out, out + n, __ATOMIC_RELEASE);
        return true;
    }
    // The taking side: forget what is left.
    void clear() {
        __atomic_store_n(&out, __atomic_load_n(&in, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        flows = false;
    }
private:
    uint32_t *const at;
    uint32_t in = 0, out = 0, least = kSpare;
    bool flows = false;
};

}  // namespace a14
