// SPDX-License-Identifier: GPL-2.0-only
// Starts the two controllers of A14UsbPower.h on a model of the hardware that insists on power, clocks and resets in the right order, and
// checks what is written to the SMMU. g++ -std=c++20 -Wall -Wextra -I package/a14-ports tests/a14-ports.cpp -o /tmp/a14-ports && /tmp/a14-ports
#include "A14UsbPower.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
using namespace a14;

struct Laptop {
    std::map<uint32_t, uint32_t> reg;
    std::set<uint32_t> written;
    std::string wrong;
    const UsbCore &core;
    bool deadLink = false, deadCore = false;
    uint32_t stuckClock = 0;
    unsigned waited = 0;

    explicit Laptop(const UsbCore &c) : core(c) {
        reg[kGcc + c.power] = 1;
        for (uint32_t clock : c.clocks) reg[kGcc + clock] = 1u << 31;
        for (uint32_t clock : c.auxClocks) if (clock) reg[kGcc + clock] = 1u << 31;
        for (const UsbPhy &p : c.phy) if (p.superPower) reg[kGcc + p.superPower] = 1;
    }
    bool on(uint32_t domain) { return !(reg[kGcc + domain] & 1); }
    bool runs(uint32_t clock) { return reg[kGcc + clock] & 1; }
    bool ready() {
        if (!on(core.power) || (reg[kGcc + core.reset] & 1)) return false;
        for (uint32_t clock : core.clocks) if (!runs(clock)) return false;
        return reg[kGcc + core.masterSource + 4] == (1u << 8 | 5);
    }
    void touch(uint32_t at) {
        // Never the drive's controller or its PHYs, clocks and resets.
        const bool drive = (at >= 0x0a600000 && at < 0x0a700000) || (at >= 0x00fd5000 && at < 0x00fd9000) || (at >= kGcc + 0x39000 && at < kGcc + 0x3a000) ||
                           at == kGcc + 0x12000 || (at >= kGcc + 0x50000 && at < kGcc + 0x51000);
        if (drive) wrong = "the drive's hardware";
        if (at >= core.base && at < core.base + 0x100000 && !ready()) wrong = "the controller without power or clocks";
        for (const UsbPhy &p : core.phy) {
            if (p.high && at >= p.high && at < p.high + 0x1000 && ((reg[kGcc + p.highReset] & 1) || !(reg[kTcsr + p.highClock] & 1))) wrong = "USB 2 PHY";
            if (p.super && at >= p.super && at < p.super + 0x2000 &&
                (!on(p.superPower) || !runs(core.auxClocks[0]) || (reg[kGcc + p.superReset] & 1) || (reg[kGcc + p.superPhyReset] & 1))) wrong = "USB 3 PHY";
        }
    }
    uint32_t read(uint32_t at) {
        touch(at);
        uint32_t value = reg[at];
        const auto gdsc = [&](uint32_t offset) {
            if (!offset) return;
            if (at == kGcc + offset && on(offset)) value |= 1u << 31;
            if (at == kGcc + offset + 4 && on(offset)) value |= 1u << 16;
        };
        gdsc(core.power);
        const auto branch = [&](uint32_t offset) { if (offset && at == kGcc + offset) value = (value & 1) | (value & 1 && offset != stuckClock ? 0 : 1u << 31); };
        for (uint32_t clock : core.clocks) branch(clock);
        for (uint32_t clock : core.auxClocks) branch(clock);
        for (const UsbPhy &p : core.phy) {
            gdsc(p.superPower);
            if (p.super && at == p.super + 0x214) {
                const bool started = (reg[p.super + 0x244] & 3) == 3 && !(reg[p.super + 0x200] & 1) && (reg[p.super + 0x240] & 1) && runs(p.superPipe);
                value = started && !deadLink ? 0 : 1u << 6;
            }
        }
        if (at == core.base + 0xc120) value = deadCore ? 0 : 0x33313130;
        if (at == core.base) value = 0x01100020;
        if (at == core.base + 0x24) value = waited > 300 ? 0 : 1u << 11;
        return value;
    }
    void write(uint32_t at, uint32_t value) {
        touch(at);
        written.insert(at);
        reg[at] = at == kGcc + core.masterSource || at == kGcc + core.utmiSource || (core.auxSource && at == kGcc + core.auxSource) ? value & ~1u : value;
    }
    void sleep(unsigned ms) { waited += ms * 1000; }
    void delay(unsigned us) { waited += us; }
};

struct Smmu {
    std::map<uint32_t, uint32_t> reg;
    bool stubborn = false;
    uint32_t read(uint32_t at) { return reg[at]; }
    void write(uint32_t at, uint32_t value) {
        if (stubborn && at >= 0xc00 && at < 0xe00) return;
        if ((at & 0xfff) == 0x58 && at >= 0x40000) value = reg[at] & ~value;    // faults go away when written
        reg[at] = value;
    }
};

// The arbiter of the power controllers, with the repeater at place 300 of the second bus.
struct Bus {
    std::map<uint32_t, uint32_t> reg;
    uint8_t chip[256] = {};
    uint32_t owner = 0;
    unsigned writes = 0;
    bool dead = false;
    uint32_t read(uint32_t at) {
        if (at == 0x0c400000) return 0x70000000;
        if (at == 0x0c400004) return 290;
        if (at == 0x0c400008) return 40;
        if (at == 0x0c402000 + 4 * 100) return 0xafd << 8;      // the same number on the first bus is another chip
        if (at == 0x0c402000 + 4 * 300) return 0xafd << 8;
        if (at == 0x0c432000 + 4 * 10) return owner;
        return reg[at];
    }
    void write(uint32_t at, uint32_t value) {
        reg[at] = value;
        ++writes;
        const uint32_t watch = 0x0c440000 + 0x20 * 300, send = 0x0c500000 + 0x1000 * 300;
        CHECK((at >= watch && at < watch + 0x20) || (at >= send && at < send + 0x1000));
        if (dead) return;
        if (at == watch) {
            CHECK(value >> 27 == 1);
            const uint8_t r = value >> 4;
            reg[watch + 0x18] = r == 8 ? (chip[0x46] & 0x80) : chip[r];
            reg[watch + 8] = 1;
        }
        if (at == send) {
            CHECK(value >> 27 == 0);
            chip[uint8_t(value >> 4)] = reg[send + 0x10];
            reg[send + 8] = 1;
        }
    }
    void delay(unsigned) {}
};

// Polls every 200 ms, as A14Ports.cpp does.
void stuckPorts()
{
    Stuck s;
    for (int i = 0; i < 500; ++i) CHECK(!s.look(false, false));             // nothing plugged in
    for (int i = 0; i < 10; ++i) CHECK(!s.look(true, false));               // two seconds to get going
    for (int i = 0; i < 500; ++i) CHECK(!s.look(true, true));               // works
    unsigned starts = 0, first = 0;
    for (unsigned i = 0; i < 500; ++i) if (s.look(i % 5 != 0, false) && !starts++) first = i;   // comes and goes with each try
    CHECK(starts == 2 && first >= 19 && first < 30);
    for (int plug = 0; plug < 20; ++plug) {
        for (int i = 0; i < 30; ++i) starts += s.look(false, false);
        for (int i = 0; i < 100; ++i) starts += s.look(true, false);
    }
    CHECK(starts == 8);
}

int main()
{
    stuckPorts();
    CHECK(kUsbCores[0].base != 0x0a600000 && kUsbCores[1].base != 0x0a600000);
    for (const UsbCore &core : kUsbCores) {
        UsbStep links[2] = {};
        Laptop l(core);
        UsbPower<Laptop> usb(l, core);
        CHECK(!usb.answers());
        CHECK(l.wrong.empty());
        CHECK(usb.start(links) == kUsbReady);
        if (!l.wrong.empty()) printf("touched too early: %s\n", l.wrong.c_str());
        CHECK(l.wrong.empty());
        CHECK(usb.answers());
        CHECK((l.reg[core.base + 0xc110] >> 12 & 3) == 1);
        const bool fast = core.phy[0].super;
        CHECK(links[0] == (fast ? kUsbReady : kUsbNoLink));
        // Without the fast part the controller runs from the USB 2 clock.
        CHECK(l.written.count(core.base + 0xf8808) == !fast);
        if (!fast) CHECK((l.reg[core.base + 0xf8808] & 0x109) == 9);
        // With a fast part of its own (A14UsbFast.h) the controller of the second USB-C port keeps that one's clock, until it is told otherwise.
        if (!fast) {
            Laptop own(core);
            UsbPower<Laptop> other(own, core);
            CHECK(other.start(links, [] { return true; }) == kUsbReady && links[0] == kUsbReady && !own.written.count(core.base + 0xf8808));
            other.slow();
            CHECK(own.wrong.empty() && (own.reg[core.base + 0xf8808] & 0x109) == 9);
            links[0] = kUsbNoLink;
        }
        // A new start of the USB 2 parts leaves the same settings and touches nothing of the fast ones.
        const auto before = l.reg;
        l.written.clear();
        usb.again(true);
        CHECK(l.reg[core.phy[0].high + 0x54] == 0x0b && l.reg[core.phy[0].high + 0x5c] == 0x90 && l.reg[core.phy[0].high + 0x60] == 1);
        usb.again(false);
        CHECK(l.wrong.empty() && l.reg == before);
        for (uint32_t at : l.written) for (const UsbPhy &p : core.phy) CHECK(!p.super || at < p.super || at >= p.super + 0x2000);
        for (unsigned i = 0; i < core.phys; ++i) {
            // What qcom_snps_eusb2_hsphy_init leaves behind.
            const uint32_t p = core.phy[i].high;
            CHECK(l.reg[p + 0x54] == 0x4b && l.reg[p + 0x50] == 0 && l.reg[p + 0x5c] == 0xc8 && l.reg[p + 0x60] == 0 && l.reg[p + 0x94] == 0);
            CHECK(l.reg[p + 0x68] == 0x21 && l.reg[p + 0x6c] == 0x50 && l.reg[p + 0x64] == 0x14 && l.reg[p + 0x7c] == 0x48 && l.reg[p + 0x78] == 0x18);
            if (const uint32_t pin = core.phy[i].releasePin) CHECK(l.reg[kTlmm + 0x1000 * pin] & 0x200 && l.reg[kTlmm + 0x1000 * pin + 4] == 2);
        }
        if (fast) {
            Laptop dead(core);
            dead.deadLink = true;
            CHECK(UsbPower<Laptop>(dead, core).start(links) == kUsbReady && links[0] == kUsbNoLink && links[1] == kUsbNoLink);
            CHECK(dead.written.count(core.base + 0xf8808) && dead.wrong.empty());
        }
        for (uint32_t clock : core.clocks) {
            Laptop stuck(core);
            stuck.stuckClock = clock;
            CHECK(UsbPower<Laptop>(stuck, core).start(links) == kUsbNoClock && stuck.wrong.empty());
            CHECK(!stuck.written.count(core.base + 0xc110));
        }
        Laptop none(core);
        none.deadCore = true;
        CHECK(UsbPower<Laptop>(none, core).start(links) == kUsbNoCore);
    }

    uint64_t table[kSmmuTableEntries];
    smmuCachedTable(table);
    CHECK(!table[0] && !table[1] && !table[64] && table[2] == 0x80000741 && table[34] == 0x880000741);
    const auto fresh = [] {
        Smmu s;
        s.reg[0x20] = 1u << 30 | 128;
        s.reg[0x24] = 5u << 28 | 64;                        // 64 pages, 64 banks
        s.reg[0x28] = 2 << 4;
        s.reg[0x800] = 1u << 31 | 0x1420; s.reg[0xc00] = 3; // the drive
        s.reg[(64 + 62) << 12] = 1;                         // the firmware uses this one
        return s;
    };
    const uint64_t pa = 0x8a0001000;
    {
        Smmu s = fresh();
        s.reg[0x804] = 1u << 31 | 0x1460; s.reg[0xc04] = 63;    // the firmware lets it through, uncached
        uint32_t bank = 0xff;
        SmmuPlace a, b;
        CHECK(smmuCached(s, 0x1400, 0x1420, pa, bank, a) == kCachedDone && bank == 61 && a.group == 2);
        CHECK(s.reg[0x808] == (1u << 31 | 0x1400) && s.reg[0xc08] == 61);
        const uint32_t at = (64 + 61) << 12;
        CHECK(s.reg[at + 0x20] == uint32_t(pa) && s.reg[at + 0x24] == 8 && s.reg[at + 0x38] == 0xff && s.reg[at] & 1 && (s.reg[at + 0x30] & 63) == 28);
        CHECK(smmuCached(s, 0x1460, 0x1420, pa, bank, b) == kCachedDone && bank == 61 && b.group == 1 && b.target == 63 && s.reg[0xc04] == 61);
        CHECK(s.reg[0x800] == (1u << 31 | 0x1420) && s.reg[0xc00] == 3);
    }
    {
        // One entry for all the ports, the drive's too: nothing may change.
        Smmu s = fresh();
        s.reg[0x800] = 1u << 31 | 0x60u << 16 | 0x1400;
        const auto before = s.reg;
        uint32_t bank = 0xff;
        SmmuPlace a;
        CHECK(smmuCached(s, 0x1460, 0x1420, pa, bank, a) == kCachedShared);
        for (const auto &[at, value] : before) CHECK(s.reg[at] == value);
    }
    {
        Smmu s = fresh();
        s.stubborn = true;
        uint32_t bank = 0xff;
        SmmuPlace a;
        CHECK(smmuCached(s, 0x1460, 0x1420, pa, bank, a) == kCachedRefused && !(s.reg[0x804] >> 31));
        Smmu odd;
        CHECK(smmuCached(odd, 0x1460, 0x1420, pa, bank, a) == kCachedOdd);
    }

    Bus bus;
    CHECK(usbRepeater(bus) == 0x80 && bus.chip[0x46] == 0x80 && bus.chip[0x51] == 5 && bus.chip[0x54] == 3 && bus.chip[0x57] == 2 && bus.chip[0xe8] == 0x40);
    CHECK(usbRepeater(bus) == 0x8080);
    Bus other;
    other.owner = 2;
    CHECK(usbRepeater(other) == -1 && !other.writes);
    Bus dead;
    dead.dead = true;
    CHECK(usbRepeater(dead) == -1);
    // On, suspended, asking for the wake, the same without a device, and a dead controller.
    CHECK(!portResumes(0xe000603) && !portResumes(0xe000663) && portResumes(0xe0007e3) && !portResumes(0xe0007e2) && !portResumes(~0u));
    // One second with a report every 24 ms, and the wait at the end of transfers of every length up to 30 ms.
    unsigned looks = 0;
    for (uint64_t us = 0, last = 0; us < 1000000; ++looks) {
        us += lookAgainUs(us - last, true);
        while (us - last >= 24000) last += 24000;
    }
    CHECK(looks < 1100 && looks > 250);
    for (uint64_t length = 1; length < 30000; ++length) {
        uint64_t us = 0;
        while (us < length) us += lookAgainUs(us, true);
        CHECK(us - length <= (length < 1000 ? 100 : length / 4 + 1));
    }
    CHECK(lookAgainUs(~0ull / 1000, true) == 4000 && lookAgainUs(1000000, false) == 20000);
    puts("a14-ports: PASS");
}
