// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fits a picture to the panel. macOS draws a scaled display mode (Settings, Displays, text size) at the size of that mode and leaves the
// rest to the display hardware, which this port does not program. So a part of the picture is stretched over a part of the panel here,
// with bilinear filtering, and the rest of the panel is black. Integers only: the kernel does not use vector registers. Has no kernel
// dependencies; tests/a14-scale.cpp checks it on the host.
#pragma once
#include <stdint.h>

namespace a14 {
struct Rect { uint32_t x, y, width, height; };

struct Fit {
    Rect from, to;            // in the picture, on the panel
    uint32_t width, height;   // of the panel

    // Whether both rectangles lie in their picture. Sizes above 16384 are refused, so sums cannot overflow.
    static bool inside(const Rect &r, uint64_t w, uint64_t h) {
        return r.width && r.height && r.x <= 16384 && r.y <= 16384 && r.width <= 16384 && r.height <= 16384 &&
            r.x + r.width <= w && r.y + r.height <= h;
    }
    bool valid(uint64_t pictureWidth, uint64_t pictureHeight) const {
        return inside(from, pictureWidth, pictureHeight) && inside(to, width, height);
    }
    bool whole() const {
        return !from.x && !from.y && !to.x && !to.y && from.width == width && from.height == height && to.width == width && to.height == height;
    }

    // The same for a panel of another size that shows the whole of this one.
    Fit onto(uint32_t w, uint32_t h) const {
        Fit f = {from, {to.x * w / width, to.y * h / height, 0, 0}, w, h};
        f.to.width = (to.x + to.width) * w / width - f.to.x;
        f.to.height = (to.y + to.height) * h / height - f.to.y;
        if (!f.to.width || !f.to.height) f.to = {0, 0, 1, 1};
        return f;
    }

    // The identity this port gives macOS has a camera housing, so macOS puts a scaled mode below it and leaves bars at the top and the
    // sides: 1831x1146 at 45,51 for 1282x802. This panel has no such thing. A picture that is shrunk whole gets all the room there is,
    // and the last 1.5% of a side is stretched away. Parts of another shape stay where they were put, and so do those drawn pixel for pixel,
    // unless they have the panel's shape and miss all its sides, as macOS's 1832x1144 does at 44,52.
    void fill() {
        if (!inside(to, width, height) || !inside(from, ~0ULL, ~0ULL)) return;
        const auto near = [](uint64_t a, uint64_t b) { return (a > b ? a - b : b - a) * 200 <= 3 * b; };
        if (from.width == to.width && from.height == to.height &&
            (to.width == width || to.height == height || !near(uint64_t(from.width) * height, uint64_t(from.height) * width))) return;
        if (!near(uint64_t(to.width) * from.height, uint64_t(to.height) * from.width)) return;
        uint32_t w = width, h = uint32_t((uint64_t(width) * from.height + from.width / 2) / from.width);
        if (h > height) {
            h = height;
            w = uint32_t((uint64_t(height) * from.width + from.height / 2) / from.height);
        }
        if (near(w, width)) w = width;
        if (near(h, height)) h = height;
        if (!w || !h || w > width || h > height || (w <= to.width && h <= to.height)) return;
        to = {(width - w) / 2, (height - h) / 2, w, h};
    }

    // Where the middle of pixel `at` of `count` falls among `size` pixels: the pixel before it, and how far on to the next, in 32nds.
    struct Point { uint32_t first, next, part; };
    static Point point(uint32_t at, uint32_t count, uint32_t size) {
        const int64_t where = (int64_t(2 * at + 1) * size * 32 / count - 32) / 2;   // in 32nds, from the middle of the first pixel
        const uint32_t p = where < 0 ? 0 : uint32_t(where), first = p / 32 < size - 1 ? p / 32 : size - 1;
        return {first, first + 1 < size ? first + 1 : first, first == size - 1 ? 0 : p % 32};
    }
    // The rows of the picture that panel rows first to last (not included) read; none gives {0, 0}.
    void reads(uint32_t first, uint32_t last, uint32_t &begin, uint32_t &end) const {
        begin = end = 0;
        if (first < to.y) first = to.y;
        if (last > to.y + to.height) last = to.y + to.height;
        if (first >= last) return;
        begin = from.y + point(first - to.y, to.height, from.height).first;
        end = from.y + point(last - 1 - to.y, to.height, from.height).next + 1;
    }

    // Each colour of a pixel in 21 bits of its own, so that one multiplication weighs all three.
    static uint64_t spread(uint32_t p) { return (p & 0xff) | uint64_t(p & 0xff00) << 13 | uint64_t(p & 0xff0000) << 26; }
    // Draws panel rows first to last. Pixels have 8 bits a colour, blue lowest. `scratch` has room for 2 * width values. All of it can be
    // moved by a few pixels to the right and down (A14Shift.h); the outermost pixels then fill the gap at the edge.
    void draw(uint8_t *out, uint64_t outStride, const uint8_t *in, uint64_t inStride, uint32_t first, uint32_t last, uint64_t *scratch,
              int32_t right = 0, int32_t down = 0) const {
        constexpr uint32_t kBlack = 0xff000000;
        constexpr uint64_t kHalf = 512 | 512ULL << 21 | 512ULL << 42;
        uint64_t *lines[2] = {scratch, scratch + width};
        uint32_t held[2] = {~0u, ~0u};
        const auto within = [](int64_t v, uint32_t most) { return v < 0 ? 0 : v > most ? most : uint32_t(v); };
        const uint32_t begin = within(int64_t(to.x) + right, width), end = within(int64_t(to.x) + to.width + right, width);
        for (uint32_t line = first; line < last; ++line) {
            uint32_t *pixels = reinterpret_cast<uint32_t *>(out + line * outStride);
            const uint32_t row = within(int64_t(line) - down, height - 1);
            if (row < to.y || row >= to.y + to.height) {
                for (uint32_t x = 0; x < width; ++x) pixels[x] = kBlack;
                continue;
            }
            const Point y = point(row - to.y, to.height, from.height);
            // The rows above and below, stretched sideways. Most serve several rows of the panel.
            if (held[0] != y.first && held[1] == y.first) {
                uint64_t *line = lines[0]; lines[0] = lines[1]; lines[1] = line;
                held[1] = held[0]; held[0] = y.first;
            }
            const uint32_t wanted[2] = {y.first, y.next};
            for (unsigned i = 0; i < 2; ++i) {
                if (held[i] == wanted[i]) continue;
                held[i] = wanted[i];
                const uint32_t *source = reinterpret_cast<const uint32_t *>(in + (from.y + wanted[i]) * inStride) + from.x;
                // point() for each x, without its division.
                const uint64_t step = (uint64_t(from.width) << 32) / to.width;
                int64_t where = int64_t(step / 2) - (1LL << 31);
                for (uint32_t x = 0; x < to.width; ++x, where += int64_t(step)) {
                    const uint64_t p = where < 0 ? 0 : uint64_t(where);
                    const uint32_t at = uint32_t(p >> 32);
                    const uint64_t a = spread(source[at < from.width ? at : from.width - 1]);
                    const uint64_t b = at + 1 < from.width ? spread(source[at + 1]) : a;
                    lines[i][x] = a * 32 + (b - a) * (p >> 27 & 31);
                }
            }
            const uint64_t *above = lines[0], *below = lines[1];
            const auto pixel = [above, below, part = y.part](uint32_t x) {
                const uint64_t a = above[x], b = below[x], sum = a * 32 + (b - a) * part + kHalf;
                return kBlack | uint32_t(sum >> 10 & 0xff) | uint32_t(sum >> 23 & 0xff00) | uint32_t(sum >> 36 & 0xff0000);
            };
            const uint32_t before = to.x ? kBlack : pixel(0), after = to.x + to.width < width ? kBlack : pixel(to.width - 1);
            for (uint32_t x = 0; x < begin; ++x) pixels[x] = before;
            uint32_t *const middle = pixels + begin;
            const uint32_t skipped = uint32_t(int64_t(begin) - right - to.x);
            for (uint32_t x = 0; x < end - begin; ++x) middle[x] = pixel(skipped + x);
            for (uint32_t x = end; x < width; ++x) pixels[x] = after;
        }
    }
};
}
