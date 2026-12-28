// SPDX-License-Identifier: GPL-2.0-only
// The USB 3 part of the second USB-C port on a model of the PHY, the chip at the plug, its supplies and its bus.
// g++ -std=c++20 -Wall -Wextra -I package/a14-ports tests/a14-ports-fast.cpp -o /tmp/a14-ports-fast && /tmp/a14-ports-fast
#include "A14UsbFast.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
using namespace a14;

struct Laptop {
    static constexpr uint32_t phy = 0x00fda000;
    std::map<uint32_t, uint32_t> reg;
    std::string wrong;
    uint8_t chip[3] = {};
    bool deadPhy = false, deadChip = false, stubborn = false, deadBus = false;
    unsigned us = 0, resets = 0, wokeAt = 0;

    Laptop() {
        reg[kGcc + 0x2a024] = 1;
        reg[kGcc + 0x428ac] = 0x501;
    }
    uint32_t pin(uint32_t n) { return kTlmm + 0x1000 * n; }
    bool up(uint32_t n) { return (reg[pin(n)] & 0x23c) == 0x200 && reg[pin(n) + 4] & 2; }
    bool chipOn() { return up(186) && up(188) && up(175) && up(176); }
    bool phyOn() {
        return !(reg[kGcc + 0x2a024] & 1) && !(reg[kGcc + 0x2a000] & 1) && !(reg[kGcc + 0x2a010] & 1) && reg[kGcc + 0xa1060] & 1 && reg[kGcc + 0xa1064] & 1 &&
               reg[kTcsr + 0x15120] & 1;
    }
    void touch(uint32_t at, bool write) {
        if (at >= phy && at < phy + 0x3000) { if (!phyOn()) wrong = "PHY without power or clocks"; return; }
        if (!write) return;
        for (uint32_t own : {0x2a024u, 0x2a000u, 0x2a010u, 0xa1074u, 0xa1078u, 0xa1060u, 0xa1064u, 0xa1068u, 0xa106cu, 0xa1070u, 0x52020u, 0x428a8u, 0x428acu})
            if (at == kGcc + own) return;
        for (uint32_t own : {14u, 15u, 175u, 176u, 186u, 188u}) if (at == pin(own) || at == pin(own) + 4) return;
        if (at != kTcsr + 0x15120) { char s[60]; snprintf(s, sizeof s, "elsewhere, %x", at); wrong = s; }
    }
    uint32_t read(uint32_t at) {
        touch(at, false);
        const uint32_t v = reg[at];
        if (at == kGcc + 0x2a028) return reg[kGcc + 0x2a024] & 1 ? 0 : 1u << 16;
        for (uint32_t c : {0xa1060u, 0xa1064u}) if (at == kGcc + c) return v & 1 ? 1 : 1u << 31;
        for (uint32_t c : {0x23000u, 0x23004u, 0x23008u, 0x23018u}) if (at == kGcc + c) return deadBus ? 1u << 31 : 1u << 31 | 2;
        if (at == kGcc + 0x4289c) return reg[kGcc + 0x52020] >> 17 & 1 ? 0 : 1u << 31;
        if (at == phy + 0x1414) {
            const bool started = (reg[phy + 0x1444] & 3) == 3 && !(reg[phy + 0x1400] & 1) && reg[phy + 0x1440] & 1 && reg[phy] == 1 && !(reg[phy + 0x1c] & 0xc) &&
                                 reg[phy + 0x1000 + 0x88] == 0x82 && reg[phy + 0x400 + 0x78] == 5 && reg[phy + 0xa00 + 0x78] == 5 && reg[phy + 0x600 + 0x8] == 9 &&
                                 reg[phy + 0xc00 + 0x8] == 9 && reg[kGcc + 0xa1068] & 1 && !(reg[kGcc + 0xa106c] & 3);
            return started && !deadPhy ? 0 : 1u << 6;
        }
        return v;
    }
    void write(uint32_t at, uint32_t value) {
        touch(at, true);
        const bool was = chipOn();
        if (at == kGcc + 0x2a000 && value & 1) for (auto &r : reg) if (r.first >= phy && r.first < phy + 0x3000) r.second = r.first == phy + 0x1400;
        reg[at] = at == kGcc + 0xa1074 || at == kGcc + 0x428a8 ? value & ~1u : value;
        if (was && !chipOn()) { ++resets; chip[0] = chip[1] = chip[2] = 0; }
        if (!was && chipOn()) wokeAt = us;
    }
    void sleep(unsigned ms) { us += ms * 1000; }
    void delay(unsigned n) { us += n; }
    // The chip's bus
    bool write(uint8_t address, const uint8_t *bytes, uint32_t count) {
        if (deadChip || address != 8 || count != 2 || bytes[0] > 2 || !chipOn() || us - wokeAt < 60000) return false;
        if (!stubborn) chip[bytes[0]] = bytes[1];
        return true;
    }
    bool writeRead(uint8_t address, const uint8_t *bytes, uint32_t count, uint8_t *to, uint32_t room) {
        if (deadChip || address != 8 || count != 1 || room != 1 || bytes[0] > 2 || !chipOn() || us - wokeAt < 60000) return false;
        *to = chip[bytes[0]];
        return true;
    }
};
using Fast = UsbFast<Laptop, Laptop>;
#define FINE(l) do { if (!(l).wrong.empty()) printf("%s\n", (l).wrong.c_str()); CHECK((l).wrong.empty()); } while (0)

int main()
{
    // From nothing, with the plug either way.
    for (uint32_t other : {0u, 1u}) {
        Laptop l;
        Fast f(l, l);
        l.reg[l.pin(123) + 4] = other;
        CHECK(f.bus() && l.reg[kGcc + 0x428ac] == 0 && (l.reg[l.pin(14)] >> 2 & 15) == 2 && (l.reg[l.pin(15)] >> 2 & 15) == 2);
        CHECK(f.start() == kFastReady && !f.moved());
        CHECK(l.chip[0] == (0x21 | other << 1) && !l.chip[1] && !l.chip[2] && l.reg[Laptop::phy + 0x10] == (2 | other));
        FINE(l);
        // The plug is turned, ten times.
        for (uint32_t i = 1; i <= 10; ++i) {
            l.reg[l.pin(123) + 4] = other ^ (i & 1);
            CHECK(f.moved() && f.turn() == kFastReady && !f.moved());
            CHECK(l.chip[0] == (0x21 | (other ^ (i & 1)) << 1) && l.reg[Laptop::phy + 0x10] == (2 | (other ^ (i & 1))));
        }
        CHECK(!l.resets);
        FINE(l);
    }
    {   // The firmware left the chip on: it stays on.
        Laptop l;
        Fast f(l, l);
        for (uint32_t n : {186u, 188u, 175u, 176u}) { l.reg[l.pin(n)] = 0x200; l.reg[l.pin(n) + 4] = 3; }
        l.chip[0] = 1;
        l.us = 100000;
        CHECK(f.bus() && f.start() == kFastReady && !l.resets && l.chip[0] == 0x21);
        FINE(l);
    }
    {   // On, but it does not answer: once off and on.
        Laptop l;
        Fast f(l, l);
        for (uint32_t n : {186u, 188u, 175u, 176u}) { l.reg[l.pin(n)] = 0x200; l.reg[l.pin(n) + 4] = 3; }
        l.us = 100000;
        CHECK(f.bus() && f.start() == kFastReady && l.resets == 1);
    }
    // A screen's lines: with USB 3 beside them, alone, and a cable with a DisplayPort plug, either way up, again and again. Nothing for the PHY.
    for (uint32_t other : {0u, 1u}) {
        Laptop l;
        Fast f(l, l);
        const struct { uint32_t pins; uint8_t first, second; } kinds[] = {{4, 0x21, 0x87}, {3, 0x01, 0x87}, {5, 0x01, 0x81}};
        CHECK(f.bus());
        for (const auto &k : kinds) {
            CHECK(f.screen(other, k.pins) == kFastReady && l.chip[0] == (k.first | other << 1) && l.chip[1] == k.second && !l.chip[2]);
            f.rest();
            CHECK(l.chip[0] == 1 && !l.chip[1]);
        }
        // Between screens the chip stays on; only when asked to does it begin from zero.
        const unsigned before = l.resets;
        CHECK(f.screen(other, 4) == kFastReady && l.resets == before && f.screen(other, 4, true) == kFastReady && l.resets == before + 1);
        uint8_t bytes[3];
        CHECK(f.look(bytes, 3) == 3 && bytes[0] == (0x21 | other << 1) && bytes[1] == 0x87);
        f.hide();
        CHECK(f.screen(other, 6) == kFastRefused && f.screen(other, 0) == kFastRefused && !l.chip[0]);
        for (const auto &r : l.reg) CHECK(r.first < Laptop::phy || r.first >= Laptop::phy + 0x3000);
        FINE(l);
    }
    // What fails is named, and the port is left as one for USB 2.
    { Laptop l; l.deadBus = true; Fast f(l, l); CHECK(!f.bus()); }
    { Laptop l; l.deadChip = true; Fast f(l, l); CHECK(f.bus() && f.start() == kFastNoChip && f.screen(false, 4) == kFastNoChip); }
    { Laptop l; l.deadPhy = true; Fast f(l, l); CHECK(f.bus() && f.start() == kFastNoLock); f.hide(); CHECK(!l.chip[0]); }
    { Laptop l; l.stubborn = true; Fast f(l, l); CHECK(f.bus() && f.start() == kFastRefused && f.screen(false, 4) == kFastRefused); }
    puts("a14-ports-fast: PASS");
}
