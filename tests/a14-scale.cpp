// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14Scale.h:
//   g++ -std=c++20 -O1 -g -fsanitize=address,undefined -I package/yoga-usb tests/a14-scale.cpp -o /tmp/a14-scale && /tmp/a14-scale
#include "A14Scale.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using a14::Fit;
#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static double at(const std::vector<uint32_t> &in, uint32_t pitch, const Fit &f, double x, double y, unsigned shift) {
    auto clamp = [](double v, double most) { return v < 0 ? 0 : v > most ? most : v; };
    x = clamp(x, f.from.width - 1); y = clamp(y, f.from.height - 1);
    const uint32_t x0 = uint32_t(x), y0 = uint32_t(y), x1 = x0 + 1 < f.from.width ? x0 + 1 : x0, y1 = y0 + 1 < f.from.height ? y0 + 1 : y0;
    auto p = [&](uint32_t px, uint32_t py) { return double(in[size_t(f.from.y + py) * pitch + f.from.x + px] >> shift & 0xff); };
    const double u = x - x0, v = y - y0;
    return (p(x0, y0) * (1 - u) + p(x1, y0) * u) * (1 - v) + (p(x0, y1) * (1 - u) + p(x1, y1) * u) * v;
}

// Draws in four bands, as the presenter does, and compares every pixel with the same filter in floating point.
static void fit(const char *name, uint32_t pw, uint32_t ph, uint32_t pad, const Fit &f, bool noise, double tolerance) {
    CHECK(f.valid(pw, ph));
    const uint32_t pitch = pw + pad;
    std::vector<uint32_t> in(size_t(pitch) * ph, 0xdeadbeef);
    for (uint32_t y = 0; y < ph; ++y)
        for (uint32_t x = 0; x < pw; ++x)
            in[size_t(y) * pitch + x] = noise ? (x * 2654435761u ^ y * 40503u * 65537u) : 0xff000000u | (x * 255 / pw) << 16 | (y * 255 / ph) << 8 | (x + y) * 255 / (pw + ph);
    // The guard after each row and at the end must stay.
    const uint32_t outPitch = f.width + 3;
    std::vector<uint32_t> out(size_t(outPitch) * f.height, 0x12345678);
    std::vector<uint64_t> scratch(2 * size_t(f.width));
    for (unsigned band = 0; band < 4; ++band) {
        const uint32_t first = f.height * band / 4, last = f.height * (band + 1) / 4;
        uint32_t begin, end;
        f.reads(first, last, begin, end);
        CHECK(end <= f.from.y + f.from.height && begin <= end);
        // Only the rows that reads() names may matter: the presenter refreshes no others.
        std::vector<uint32_t> only(in.size(), 0x00ff00ff);
        for (uint32_t y = begin; y < end; ++y) std::copy_n(&in[size_t(y) * pitch], pitch, &only[size_t(y) * pitch]);
        f.draw(reinterpret_cast<uint8_t *>(out.data()), outPitch * 4, reinterpret_cast<const uint8_t *>(only.data()), pitch * 4, first, last, scratch.data());
    }
    double worst = 0;
    for (uint32_t y = 0; y < f.height; ++y) {
        for (uint32_t x = 0; x < f.width; ++x) {
            const uint32_t p = out[size_t(y) * outPitch + x];
            if (x < f.to.x || y < f.to.y || x >= f.to.x + f.to.width || y >= f.to.y + f.to.height) { CHECK(p == 0xff000000); continue; }
            CHECK(p >> 24 == 0xff);
            const double sx = (x - f.to.x + .5) * f.from.width / f.to.width - .5, sy = (y - f.to.y + .5) * f.from.height / f.to.height - .5;
            for (unsigned shift = 0; shift < 24; shift += 8)
                worst = std::max(worst, std::fabs(double(p >> shift & 0xff) - at(in, pitch, f, sx, sy, shift)));
        }
        for (uint32_t x = f.width; x < outPitch; ++x) CHECK(out[size_t(y) * outPitch + x] == 0x12345678);
    }
    std::printf("%-34s worst %.2f of 255\n", name, worst);
    CHECK(worst <= tolerance);
}

// What macOS asks for, and where the picture goes.
static void fill(const char *name, Fit asked, const a14::Rect &want) {
    asked.fill();
    std::printf("%-34s %ux%u at %u,%u\n", name, asked.to.width, asked.to.height, asked.to.x, asked.to.y);
    CHECK(asked.to.x == want.x && asked.to.y == want.y && asked.to.width == want.width && asked.to.height == want.height);
    CHECK(asked.valid(asked.from.x + asked.from.width, asked.from.y + asked.from.height));
}

int main() {
    const Fit same{{0, 0, 1920, 1197}, {0, 0, 1920, 1197}, 1920, 1197};
    CHECK(same.whole());
    // Weights have 32 steps: noise may be off by 255/32 in each direction, a smooth picture by the rounding alone.
    fit("same size", 1920, 1197, 0, same, true, 0);
    fit("text size of a14-usb-9", 1282, 802, 14, {{0, 0, 1282, 802}, {0, 0, 1920, 1197}, 1920, 1197}, false, 1.5);
    fit("the same, noise", 1282, 802, 14, {{1, 1, 1280, 800}, {0, 0, 1920, 1197}, 1920, 1197}, true, 16.5);
    fit("twice as fine", 3840, 2394, 0, {{0, 0, 3840, 2394}, {0, 0, 1920, 1197}, 1920, 1197}, true, .5);
    fit("smaller, noise", 2560, 1600, 0, {{0, 0, 2560, 1600}, {0, 0, 1920, 1197}, 1920, 1197}, true, 16.5);
    fit("black at the sides", 1024, 768, 0, {{0, 0, 1024, 768}, {162, 0, 1596, 1197}, 1920, 1197}, false, 1.5);
    fit("black above and below", 1280, 720, 0, {{0, 0, 1280, 720}, {0, 58, 1920, 1080}, 1920, 1197}, false, 1.5);
    fit("sharp text at 1600x998", 3200, 1996, 0, {{0, 0, 3200, 1996}, {0, 0, 1920, 1197}, 1920, 1197}, true, 16.5);
    fit("one pixel", 1, 1, 0, {{0, 0, 1, 1}, {0, 0, 1920, 1197}, 1920, 1197}, true, .5);
    fit("one row and column", 3, 5, 0, {{1, 2, 2, 3}, {7, 9, 1, 1}, 64, 48}, true, 16.5);
    const a14::Rect panel = {0, 0, 1920, 1197};
    fill("1282x802 in a14-usb-10", {{0, 0, 1282, 802}, {45, 51, 1831, 1146}, 1920, 1197}, panel);
    fill("1526x954 in a14-usb-10", {{0, 0, 1526, 954}, {45, 52, 1831, 1144}, 1920, 1197}, panel);
    fill("2560x1596", {{0, 0, 2560, 1596}, {40, 51, 1839, 1146}, 1920, 1197}, panel);
    fill("960x599", {{0, 0, 960, 599}, {0, 0, 1920, 1197}, 1920, 1197}, panel);
    fill("whole", same, panel);
    fill("4:3 below a camera", {{0, 0, 1024, 768}, {196, 51, 1528, 1146}, 1920, 1197}, {162, 0, 1596, 1197});
    fill("16:9", {{0, 0, 1280, 720}, {60, 90, 1800, 1012}, 1920, 1197}, {0, 58, 1920, 1080});
    fill("tall", {{0, 0, 400, 1200}, {800, 100, 300, 900}, 1920, 1197}, {760, 0, 399, 1197});
    fill("stretched on purpose", {{0, 0, 1024, 768}, {0, 51, 1920, 1146}, 1920, 1197}, {0, 51, 1920, 1146});
    fill("1832x1144 in a14-usb-12", {{0, 0, 1832, 1144}, {44, 52, 1832, 1144}, 1920, 1197}, panel);
    fill("whole but for 3 rows", {{0, 0, 1920, 1197}, {0, 0, 1920, 1197}, 1920, 1200}, {0, 0, 1920, 1197});
    fill("pixel for pixel", {{0, 0, 400, 400}, {10, 20, 400, 400}, 1920, 1197}, {10, 20, 400, 400});
    // Bad requests must stay bad.
    for (Fit bad : {Fit{{0, 0, 0, 802}, {45, 51, 1831, 1146}, 1920, 1197}, Fit{{0, 0, 1282, 802}, {45, 52, 1831, 1146}, 1920, 1197},
                    Fit{{0, 0, 1282, 802}, {0xffffffff, 51, 1831, 1146}, 1920, 1197}, Fit{{0, 0, 20000, 12512}, {45, 51, 1831, 1146}, 1920, 1197}}) {
        bad.fill();
        CHECK(!bad.valid(16384, 16384));
    }
    CHECK(!(Fit{{0, 0, 1282, 803}, {0, 0, 1920, 1197}, 1920, 1197}.valid(1282, 802)));
    CHECK(!(Fit{{0, 0, 1282, 802}, {1, 0, 1920, 1197}, 1920, 1197}.valid(1282, 802)));
    CHECK(!(Fit{{0xffffffff, 0, 2, 2}, {0, 0, 1920, 1197}, 1920, 1197}.valid(1282, 802)));
    CHECK(!(Fit{{0, 0, 0, 802}, {0, 0, 1920, 1197}, 1920, 1197}.valid(1282, 802)));
    std::puts("A14 scaling PASS");
}
