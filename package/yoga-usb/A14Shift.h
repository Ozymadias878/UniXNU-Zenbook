// SPDX-License-Identifier: BSD-2-Clause-Patent
// Moves the whole picture by a pixel now and then, so that the edges of what never moves (the menu bar, the Dock) do not wear the same
// pixels of an OLED panel. The picture stays within kMost pixels of its place and is copied pixel for pixel, never blended, so it is as
// sharp as before. The pointer is part of the picture and moves with it.
//
// Nobody should see the move. So once a move is due, it waits for a picture that has little in common with the one before (another space,
// a window that opens, a cut in a film) or that follows a black screen. While none comes, nothing moves. Such changes are animated, so a
// picture is compared with one of up to kBackNs before the last, not with the last. kSamples of its pixels tell, and they are read only
// while a move is due. No kernel dependencies: tests/a14-shift.cpp.
#pragma once
#include "A14Scale.h"

namespace a14 {
struct Shift {
    static constexpr int32_t kMost = 2, kSide = 2 * kMost + 1;
    static constexpr uint32_t kPlaces = kSide * kSide, kRows = 32, kColumns = 48, kSamples = kRows * kColumns;
    static constexpr uint32_t kFar = 32;                                      // of 255: slow fades do not count as another picture
    static constexpr uint64_t kEveryNs = 180000000000ULL, kLateNs = 120000000000ULL, kBackNs = 250000000ULL;

    int32_t x = 0, y = 0;         // where the picture is now, in pixels of the panel
    uint32_t *seen = nullptr;     // room for kSamples; without it nothing ever moves
    uint64_t every = kEveryNs, next = 0, taken = 0;     // when the next move is due; 0: with the first picture; when `seen` was taken
    uint32_t place = 0, moves = 0, changed = 0, most = 0;     // most: what changed at the best moment that was not good enough
    bool placed = false, back = false, known = false;

    bool due(uint64_t now) const { return seen && now >= next; }

    // Before the copy of each picture. `dark`: the panel was black since the last one. `flush(row, bytes)` makes a row of the picture safe
    // to read. Returns whether x and y are new.
    template<class Flush>
    bool picture(uint64_t now, bool dark, const uint8_t *in, uint64_t stride, const Fit &fit, Flush flush) {
        if (!due(now)) { known = false; return false; }
        if (!next) next = now;
        changed = 0;
        if (!dark) {
            const bool compared = known, take = !known || now - taken >= kBackNs;
            for (uint32_t r = 0; r < kRows; ++r) {
                const uint8_t *row = in + (fit.from.y + uint64_t(2 * r + 1) * fit.from.height / (2 * kRows)) * stride + 4ULL * fit.from.x;
                flush(row, 4 * fit.from.width);
                for (uint32_t c = 0; c < kColumns; ++c) {
                    const uint32_t is = reinterpret_cast<const uint32_t *>(row)[uint64_t(2 * c + 1) * fit.from.width / (2 * kColumns)];
                    uint32_t &was = seen[r * kColumns + c];
                    changed += compared && far(is, was);
                    if (take) was = is;
                }
            }
            known = true;
            if (take) taken = now;
            // Half of the picture, or a quarter when none has come for two minutes.
            if (!compared || changed < (now - next >= kLateNs ? kSamples / 4 : kSamples / 2)) {
                most = changed > most ? changed : most;
                return false;
            }
        }
        step(now);
        return true;
    }
    static bool far(uint32_t a, uint32_t b) {
        for (unsigned bit = 0; bit < 24; bit += 8) {
            const uint32_t p = a >> bit & 0xff, q = b >> bit & 0xff;
            if ((p > q ? p - q : q - p) >= kFar) return true;
        }
        return false;
    }
    // To the place next to this one, through all of them and back. Each start of macOS begins at another one, because many are short.
    void step(uint64_t now) {
        if (!placed) place = uint32_t(now / 1000 % kPlaces);
        else {
            if (place + 1 == kPlaces) back = true;
            if (!place) back = false;
            place += back ? -1 : 1;
        }
        placed = true;
        known = false;
        next = now + every;
        ++moves;
        const int32_t row = int32_t(place) / kSide, column = int32_t(place) % kSide;
        x = (row & 1 ? kSide - 1 - column : column) - kMost;
        y = row - kMost;
    }

    // The pixel of the picture that pixel `at` of `count` on the panel shows, when the picture has moved by `by`. The outermost pixels are
    // repeated where the picture has left the edge, so there is no dark line.
    static uint32_t source(uint32_t at, int32_t by, uint32_t count) {
        const int64_t p = int64_t(at) - by;
        return p < 0 ? 0 : p >= count ? count - 1 : uint32_t(p);
    }
};
}
