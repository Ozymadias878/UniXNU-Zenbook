// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-headphones.cpp && ./a.out
#include "a14-headphones-fake.h"
#include <cstdio>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

// 100 ms later.
static bool changed(Chip &c, a14::Headphones<Chip> &h) { c.look(); c.us += 100000; return h.changed(); }

int main()
{
    static Chip c;
    a14::Headphones<Chip> h(c);
    CHECK(h.get(0x3404) == -1 && !c.toNobody);
    CHECK(h.open() && !c.toNobody && !c.earlyWire && !c.early && !c.outside && !h.lost && h.ear == 2);
    // Its settings, one of each kind.
    CHECK((c.chip[0x3103] & 0xce) == 0xce && c.chip[0x34d0] == 0x55 && c.chip[0x34d2] == 0x11 && (c.chip[0x3001] & 0xc0) == 0x80 && c.chip[0x3023] == 0x10);
    CHECK(c.chip[0x3014] == 0xbd && (c.chip[0x346b] & 0x10) == 0 && (c.chip[0x3120] & 0x83) == 0x82 && c.chip[0x31b1] == 8);
    // The jack: each change is told once.
    CHECK(!changed(c, h) && !h.plugged);
    for (int i = 0; i < 3; ++i) {
        c.inJack = true;
        CHECK(changed(c, h) && h.plugged && !changed(c, h) && !changed(c, h) && c.chip[0x3014] == 0x9d);
        c.inJack = false;
        CHECK(changed(c, h) && !h.plugged && !changed(c, h) && c.chip[0x3014] == 0xbd);
    }
    // In and out again between two looks: nothing to tell in the end.
    c.inJack = true;
    c.look();
    c.us += 100000;
    c.look();
    c.inJack = false;
    bool plugged = false;
    for (int i = 0; i < 4; ++i) if (changed(c, h)) plugged = h.plugged;
    CHECK(!plugged && !h.plugged);
    // Plugged in before the start.
    static Chip d;
    d.inJack = true;
    a14::Headphones<Chip> e(d);
    CHECK(e.open() && changed(d, e) && e.plugged);
    // Sound, and silence again, with the jack still watched.
    for (int i = 0; i < 2; ++i) {
        CHECK(e.ready() && !d.heard() && e.play(-10) && d.heard() && !d.loudEarly && d.reg(a14::kReceive, 0x414) == 0xf6);
        CHECK(d.reg(a14::kReceive, 0x4d4) == 0xf6 && (d.chip[0x30d3] & 0x1f) == 12 && (d.chip[0x30d6] & 0x1f) == 12);
        e.volume(5);
        CHECK(d.reg(a14::kReceive, 0x414) == 0);
        e.stop();
        CHECK(!d.heard() && !(d.chip[0x3008] & 0xcd) && !(d.chip[0x3009] & 0xfc) && !(d.chip[0x3408] & 3) && !d.buses[1].set);
        CHECK(!(d.reg(a14::kReceive, 0x400) & 0x20) && !d.reg(a14::kReceiveWire, 0x1124 + 3) && !e.lost);
        d.inJack = !d.inJack;
        CHECK(changed(d, e) && e.plugged == d.inJack);
    }
    // A headset, headphones, and a plug that is only half in for a while.
    d.inJack = false;
    changed(d, e);
    uint32_t ms = 1000;
    const auto decided = [&] { for (uint32_t i = 0; i < 40; ++i) if (e.checked(ms += 100)) return true; return false; };
    CHECK(!decided());
    for (const bool headset : {true, false, true}) {
        d.headset = headset;
        d.inJack = true;
        CHECK(changed(d, e) && !e.mic && !e.checked(ms) && !e.checked(ms + 400) && decided() && e.mic == headset && e.mv == (headset ? 1300 : 12));
        CHECK(!decided() && !(d.chip[0x3023] & 0xc0) && !(d.chip[0x3120] & 8) && d.chip[0x3014] == 0x9d);
        if (headset) {
            CHECK(e.listen() && !d.micHeard());
            e.unmute();
            CHECK(d.micHeard() && e.play(-10) && d.heard() && d.micHeard());
            e.stop();
            CHECK(d.micHeard());
            e.unlisten();
            CHECK(!d.micHeard() && !(d.chip[0x3023] & 0xc0) && !d.buses[0].set && !(d.chip[0x3408] & 0x1b));
        }
        d.inJack = false;
        CHECK(changed(d, e) && !e.mic && !decided());
    }
    d.inJack = true;
    CHECK(changed(d, e) && !e.checked(ms += 100));
    d.inJack = false;
    CHECK(!e.checked(ms += 600));
    d.inJack = true;
    CHECK(decided() && e.mic && !d.toNobody);
    // The speakers and the chip share a clock and a register for resets.
    a14::Speakers<Chip> s(d);
    CHECK(s.open() && s.wake() && s.ready() && e.get(0x3404) == 1 && !d.toNobody);

    // No chip, or one that says nothing: it ends, and soon.
    Chip none;
    none.there = false;
    a14::Headphones<Chip> n(none);
    CHECK(!n.open() && !changed(none, n) && none.us < 1000000);
    Chip deaf;
    deaf.deafChip = true;
    a14::Headphones<Chip> m(deaf);
    CHECK(!m.open() && deaf.us < 1000000);
    std::puts("A14 headphones PASS");
}
