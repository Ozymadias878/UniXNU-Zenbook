// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14Shift.h and of the moved drawing in A14Scale.h:
//   g++ -std=c++20 -O1 -g -fsanitize=address,undefined -I package/yoga-usb tests/a14-shift.cpp -o /tmp/a14-shift && /tmp/a14-shift
#include "A14Shift.h"
#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>

using a14::Fit;
using a14::Shift;
#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static constexpr uint64_t kSecond = 1000000000;
static constexpr uint32_t W = 320, H = 200;
static const Fit fit{{0, 0, W, H}, {0, 0, W, H}, W, H};

struct Desk {
    Shift shift;
    std::vector<uint32_t> room = std::vector<uint32_t>(Shift::kSamples), pixels = std::vector<uint32_t>(W * H, 0xff202020);
    uint64_t now = 100 * kSecond;
    unsigned rows = 0;
    Desk() { shift.seen = room.data(); }
    bool show(double seconds, bool dark = false) {
        now += uint64_t(seconds * 1e9);
        return shift.picture(now, dark, reinterpret_cast<const uint8_t *>(pixels.data()), 4 * W, fit, [&](const uint8_t *row, uint32_t bytes) {
            CHECK(row >= reinterpret_cast<const uint8_t *>(pixels.data()) && row + bytes <= reinterpret_cast<const uint8_t *>(pixels.data() + W * H));
            ++rows;
        });
    }
    void paint(uint32_t lines, uint32_t by) { for (uint32_t i = 0; i < W * lines; ++i) pixels[i] += by; }
};

static void moments() {
    Desk d;
    CHECK(!d.show(0));               // nothing to compare with
    CHECK(!d.show(1));               // the same picture
    d.paint(H, 0x404040);
    CHECK(d.show(1) && d.shift.moves == 1);
    // Not again for three minutes, whatever happens, and without looking.
    d.rows = 0;
    for (unsigned i = 0; i < 170; ++i) { d.paint(H, i & 1 ? 0x404040 : -0x404040); CHECK(!d.show(1)); }
    CHECK(!d.rows);
    // Then not while the picture stands still, a clock ticks, or a third of it changes.
    for (unsigned i = 0; i < 125; ++i) { d.paint(i % 10 ? 5 : H / 3, i & 1 ? 0x404040 : -0x404040); CHECK(!d.show(1)); }
    // A slow fade of all of it is not another picture.
    for (unsigned i = 0; i < 10; ++i) { d.paint(H, 0x010101 * 2); CHECK(!d.show(.02)); }
    d.paint(H * 2 / 3, 0x404040);
    CHECK(d.show(1) && d.shift.moves == 2);
    // After a long wait a third is enough, but never a still picture or a small change.
    for (unsigned i = 0; i < 3000; ++i) { d.paint(H / 10, i & 1 ? 0x404040 : -0x404040); CHECK(!d.show(1)); }
    d.paint(H / 3, 0x404040);
    CHECK(d.show(1));
    // A picture after a black screen, even the same one. Not when no move is due.
    CHECK(!d.show(10, true));
    CHECK(d.show(200, true));
    // A picture from before the wait does not count: the screen may have shown others since.
    d.paint(H, 0x303030);
    CHECK(!d.show(300));
    Desk off;
    off.shift.seen = nullptr;
    for (unsigned i = 0; i < 9; ++i) { off.paint(H, i & 1 ? 0x404040 : -0x404040); CHECK(!off.show(1000, i & 2)); }
    CHECK(!off.shift.x && !off.shift.y);
}

// A window that opens in 12 steps, none of which is another picture by itself. The move comes while it is still opening.
static void animation() {
    Desk d;
    d.show(0);
    d.show(5);
    unsigned moved = 0;
    for (unsigned step = 1; step <= 12; ++step) {
        for (uint32_t i = W * H * (step - 1) / 16; i < W * H * step / 16; ++i) d.pixels[i] = 0xffe0e0e0;
        if (d.show(1 / 60.)) moved = step;
    }
    CHECK(moved >= 8 && moved < 12);
    // The same area, but one step a second: never.
    Desk slow;
    slow.show(0);
    for (unsigned step = 1; step <= 12; ++step) {
        for (uint32_t i = W * H * (step - 1) / 16; i < W * H * step / 16; ++i) slow.pixels[i] = 0xffe0e0e0;
        CHECK(!slow.show(1));
    }
    CHECK(slow.shift.most > Shift::kSamples / 20 && slow.shift.most < Shift::kSamples / 8);
}

static void places() {
    for (uint64_t start = 0; start < Shift::kPlaces; ++start) {
        Desk d;
        d.now += start * 1000;
        CHECK(d.show(0, true));
        std::set<std::pair<int, int>> seen;
        int x = d.shift.x, y = d.shift.y;
        for (unsigned i = 0; i < 2 * (Shift::kPlaces - 1); ++i) {
            seen.insert({x, y});
            CHECK(d.show(181, true));
            CHECK(std::abs(d.shift.x - x) + std::abs(d.shift.y - y) == 1);   // one pixel at a time
            x = d.shift.x; y = d.shift.y;
            CHECK(std::abs(x) <= Shift::kMost && std::abs(y) <= Shift::kMost);
        }
        CHECK(seen.size() == Shift::kPlaces);
    }
}

// A moved picture has the very pixels of the one that is not moved, in four bands as the presenter draws them.
static void drawing(const Fit &f, uint32_t pw, uint32_t ph) {
    CHECK(f.valid(pw, ph));
    std::vector<uint32_t> in(size_t(pw) * ph), still(size_t(f.width) * f.height);
    for (size_t i = 0; i < in.size(); ++i) in[i] = uint32_t(i * 2654435761u) >> 3;
    std::vector<uint64_t> scratch(2 * size_t(f.width));
    const auto *source = reinterpret_cast<const uint8_t *>(in.data());
    f.draw(reinterpret_cast<uint8_t *>(still.data()), 4 * f.width, source, 4 * pw, 0, f.height, scratch.data());
    for (int dy = -Shift::kMost; dy <= Shift::kMost; ++dy)
        for (int dx = -Shift::kMost; dx <= Shift::kMost; ++dx) {
            const uint32_t pitch = f.width + 3;
            std::vector<uint32_t> out(size_t(pitch) * f.height, 0x12345678);
            for (unsigned band = 0; band < 4; ++band) {
                const uint32_t first = f.height * band / 4, last = f.height * (band + 1) / 4;
                uint32_t begin, end;
                f.reads(Shift::source(first, dy, f.height), Shift::source(last - 1, dy, f.height) + 1, begin, end);
                std::vector<uint32_t> only(in.size(), 0x00ff00ff);   // the presenter refreshes no other rows
                for (size_t i = size_t(begin) * pw; i < size_t(end) * pw; ++i) only[i] = in[i];
                f.draw(reinterpret_cast<uint8_t *>(out.data()), 4 * pitch, reinterpret_cast<const uint8_t *>(only.data()), 4 * pw, first, last,
                       scratch.data(), dx, dy);
            }
            for (uint32_t y = 0; y < f.height; ++y) {
                for (uint32_t x = 0; x < f.width; ++x)
                    CHECK(out[size_t(y) * pitch + x] == still[size_t(Shift::source(y, dy, f.height)) * f.width + Shift::source(x, dx, f.width)]);
                for (uint32_t x = f.width; x < pitch; ++x) CHECK(out[size_t(y) * pitch + x] == 0x12345678);
            }
        }
}

int main() {
    moments();
    animation();
    places();
    drawing({{0, 0, 640, 399}, {0, 0, 480, 299}, 480, 299}, 640, 399);       // the laptop's 4 to 3
    drawing({{1, 1, 300, 200}, {0, 0, 480, 299}, 480, 299}, 320, 210);
    drawing({{0, 0, 256, 192}, {40, 0, 400, 299}, 480, 299}, 256, 192);      // black at the sides
    drawing({{0, 0, 256, 144}, {0, 1, 480, 270}, 480, 299}, 256, 144);       // and above, by less than a move
    drawing({{0, 0, 3, 5}, {7, 9, 1, 1}, 64, 48}, 3, 5);
    std::puts("A14 shift PASS");
}
