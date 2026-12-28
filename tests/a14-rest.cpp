// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined tests/a14-rest.cpp -o /tmp/a14-rest && /tmp/a14-rest
#include "../package/yoga-usb/A14Rest.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

constexpr uint32_t kClocks = 0x0af00000, kOut = 0x0ae3a000, kLink = 0x0aea0400;
struct Display {
    std::map<uint32_t, uint32_t> reg;
    bool power = true, clock = true, needsReset = false, broken = false, video = true, wasReset = false;
    unsigned touched = 0, us = 0;
    Display() { reg[kOut] = 1; reg[kLink] = 0x02000001; }
    void inside(uint32_t at) { if (at < kClocks) { ++touched; CHECK(power && clock); } }
    uint32_t read(uint32_t at) {
        inside(at);
        if (at == kClocks + 0x9000) return power ? 0xf822f800 : 0x0022f801;
        if (at == kClocks + 0x80a8 || at == kClocks + 0x800c) return clock ? 1 : 1u << 31;
        if (at == kLink + 0x40) return video;
        return reg[at];
    }
    void write(uint32_t at, uint32_t value) {
        inside(at);
        if (at == kOut && !value) CHECK(!video);                    // the link must not wait for pictures that no longer come
        if (at == kLink + 4 && value == 1u << 8) video = false;
        if (at == kLink + 4 && value == 1u << 7) { CHECK(reg[kOut] == 1); video = !broken && (!needsReset || wasReset); }
        if (at == kLink && value & 2) wasReset = true;
        CHECK(at == kOut || at == kLink || at == kLink + 4);
        reg[at] = value;
    }
    void delay(uint32_t n) { us += n; }
};
using Stream = a14::PanelStream<Display>;

static void stream()
{
    Display d;
    Stream s(d);
    s.start();                                                      // nothing was stopped
    CHECK(!d.touched && s.last == Stream::Nothing);
    CHECK(s.stop() && s.last == Stream::Stopped && !d.reg[kOut] && !d.video && d.us < 100000);
    s.start();
    CHECK(s.last == Stream::Shown && d.video && d.reg[kOut] == 1 && d.reg[kLink] == 0x02000001);
    d.needsReset = true;
    CHECK(s.stop());
    s.start();
    CHECK(s.last == Stream::ShownLate && d.video && d.reg[kLink] == 0x02000001);
    d.broken = true;
    d.us = 0;
    CHECK(s.stop());
    s.start();
    CHECK(s.last == Stream::Dark && d.us < 400000);                 // and it comes back

    for (int off = 0; off < 4; ++off) {
        Display x;
        if (off == 0) x.power = false;
        if (off == 1) x.clock = false;
        if (off == 2) x.reg[kOut] = 0;
        if (off == 3) x.reg[kLink] = 0;
        const auto before = x.reg;
        Stream t(x);
        CHECK(!t.stop());
        t.start();
        CHECK(t.last == Stream::Nothing && (off < 2 ? !x.touched : true));
        for (auto &[at, value] : before) CHECK(x.reg[at] == value);
    }
}

struct Gcc {
    std::map<uint32_t, uint32_t> reg;
    std::set<uint32_t> written;
    bool stuck = false;
    uint32_t read(uint32_t at) { return reg[at]; }
    void write(uint32_t at, uint32_t value) {
        written.insert(at);
        for (const auto &p : a14::kUnusedParts) if (at == a14::kGcc + p.domain) {
            CHECK(p.cut);
            for (uint32_t c : p.clocks) if (c) CHECK(!(reg[a14::kGcc + c] & 1));       // the clocks first
            value = value & 1 && !stuck ? value & ~(1u << 31) : value | 1u << 31;
        }
        reg[at] = value;
    }
    void delay(uint32_t) {}
};

static void parts()
{
    Gcc g;
    for (const auto &p : a14::kUnusedParts) CHECK(!a14::partOff(g, p));
    CHECK(g.written.empty());                                       // off already: nothing is touched
    for (const auto &p : a14::kUnusedParts) {
        g.reg[a14::kGcc + p.domain] = 0xf822f800;
        for (uint32_t c : p.clocks) if (c) g.reg[a14::kGcc + c] = 1;
        uint32_t count = p.cut ? 16 : 0;
        for (uint32_t c : p.clocks) count += c != 0;
        CHECK(a14::partOff(g, p) == count && a14::partOff(g, p) == 0);
        for (uint32_t c : p.clocks) if (c) CHECK(!(g.reg[a14::kGcc + c] & 1));
    }
    // Nothing that the drive, Wi-Fi, the used USB ports or HDMI need.
    for (uint32_t at : g.written) {
        const uint32_t block = (at - a14::kGcc) >> 12;
        CHECK(block == 0x77 || block == 0x9e || block == 0x29 || block == 0xa2);
        CHECK(!(at - a14::kGcc >= 0xa2060 && at - a14::kGcc <= 0xa2078));
    }
    Gcc s;
    s.stuck = true;
    s.reg[a14::kGcc + 0x9e000] = 1u << 31;
    CHECK(!a14::partOff(s, a14::kUnusedParts[1]));
}

int main() { stream(); parts(); puts("a14-rest: PASS"); }
