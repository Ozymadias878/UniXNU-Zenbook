// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>

// Starts the A14's USB-A controller and the one of the second USB-C port, in the order of Linux: dwc3-qcom.c, dwc3/core.c,
// phy-snps-eusb2.c, phy-qcom-qmp-usb.c, gcc-x1e80100.c, tcsrcc-x1e80100.c, hamoa.dtsi and x1-asus-zenbook-a14.dtsi. The drive that macOS
// runs from has a controller of its own (0x0a600000), which nothing here names. Without the hardware itself: tests/a14-ports.cpp.
// Io: read(address), write(address, value), sleep(ms), delay(us).
namespace a14 {

struct PhyValue { uint16_t at; uint8_t value; };
struct PhyField { uint16_t at; uint8_t mask, value; };

// qcom_snps_eusb2_hsphy_init with a reference clock of 38.4 MHz: RPMH_CXO_CLK of the X1 is half of the 76.8 MHz
// crystal (clk-rpmh.c). With the numbers for 19.2 MHz a device is seen, but every packet fails.
constexpr PhyField kHighSpeedPhy[] = {
    {0x94, 0x02, 0x02}, {0x50, 0x02, 0x02}, {0x54, 0x09, 0x09}, {0x130, 0x04, 0x04}, {0x98, 0x40, 0}, {0xb8, 0x01, 0x01}, {0x54, 0x70, 0x40},
    {0x5c, 0xff, 0xc8}, {0x60, 0x0f, 0}, {0x60, 0xf0, 0}, {0x58, 0xfe, 0}, {0x68, 0xfc, 0x20}, {0x68, 0x03, 0x01}, {0x6c, 0x1f, 0x10},
    {0x70, 0x07, 0}, {0x6c, 0xc0, 0x40}, {0x64, 0x10, 0x10}, {0x7c, 0x07, 0}, {0x7c, 0x60, 0x40}, {0x7c, 0x18, 0x08}, {0x78, 0x38, 0x18},
    {0x78, 0xc0, 0}, {0x64, 0x0c, 0x0c}, {0x3c, 0x01, 0x01}, {0x54, 0x02, 0x02}, {0x54, 0x04, 0}, {0x50, 0x02, 0}, {0x64, 0x08, 0}, {0x94, 0x02, 0}};

// What differs for 19.2 MHz. Only tried when a device fails with the numbers above, so that one log tells which is right.
constexpr PhyField kSlowClock[] = {{0x54, 0x70, 0}, {0x5c, 0xff, 0x90}, {0x60, 0x0f, 0x01}};

// x1e80100_usb3_uniphy_*_tbl: the 5 Gbit/s part of a USB-A port.
constexpr PhyValue kUniPhy[] = {
    {0x0, 0xc0}, {0x4, 0x1}, {0x10, 0x2}, {0x14, 0x16}, {0x18, 0x36}, {0x1c, 0x4}, {0x20, 0x16}, {0x24, 0x41}, {0x28, 0x41}, {0x30, 0x55},
    {0x34, 0x75}, {0x38, 0x1}, {0x3c, 0x1}, {0x48, 0x25}, {0x4c, 0x2}, {0x50, 0x5c}, {0x54, 0xf}, {0x58, 0x5c}, {0x5c, 0xf}, {0x60, 0xc0},
    {0x64, 0x1}, {0x70, 0x2}, {0x74, 0x16}, {0x78, 0x36}, {0x80, 0x8}, {0x84, 0x1a}, {0x88, 0x41}, {0x90, 0x55}, {0x94, 0x75},
    {0x98, 0x1}, {0xa8, 0x25}, {0xac, 0x2}, {0xbc, 0xa}, {0xc0, 0x1}, {0xcc, 0x62}, {0xd0, 0x2}, {0xe8, 0xa}, {0x110, 0x1a},
    {0x124, 0x14}, {0x140, 0x4}, {0x170, 0x20}, {0x174, 0x16}, {0x1a4, 0xb6}, {0x1a8, 0x4b}, {0x1ac, 0x37}, {0x1b4, 0xc}, {0xe34, 0x0},
    {0xe38, 0x0}, {0xe3c, 0x1f}, {0xe40, 0x9}, {0xe84, 0xf5}, {0xe8c, 0x3f}, {0xe90, 0x3f}, {0xe94, 0x5f}, {0xea4, 0x12}, {0xee4, 0x21},
    {0x1008, 0xa}, {0x1014, 0x6}, {0x1030, 0x2f}, {0x1034, 0x7f}, {0x103c, 0xff}, {0x1040, 0xf}, {0x1044, 0x99}, {0x104c, 0x8},
    {0x1050, 0x8}, {0x1054, 0x0}, {0x1058, 0xa}, {0x1060, 0xa0}, {0x10d4, 0x54}, {0x10d8, 0xf}, {0x10dc, 0x13}, {0x10ec, 0xf},
    {0x10f0, 0x4a}, {0x10f4, 0xa}, {0x10f8, 0x7}, {0x10fc, 0x0}, {0x1110, 0x47}, {0x111c, 0x4}, {0x1124, 0xe}, {0x115c, 0x3f},
    {0x1160, 0xbf}, {0x1164, 0xff}, {0x1168, 0xdf}, {0x116c, 0xed}, {0x1170, 0xdc}, {0x1174, 0x5c}, {0x1178, 0x9c}, {0x117c, 0x1d},
    {0x1180, 0x9}, {0x11a0, 0x4}, {0x11a4, 0x38}, {0x11a8, 0xc}, {0x11b0, 0x10}, {0x11e4, 0x14}, {0x11f8, 0x8}, {0x2c4, 0xc4},
    {0x2c8, 0x89}, {0x2cc, 0x20}, {0x2d8, 0x13}, {0x2dc, 0x21}, {0x388, 0xaa}, {0x390, 0xe7}, {0x394, 0x3}, {0x3b0, 0xa}, {0x3c0, 0x88},
    {0x3c4, 0x13}, {0x3d0, 0xc}, {0x3dc, 0x4b}, {0x3ec, 0x10}, {0x1218, 0xf8}, {0x123c, 0x7}, {0x1240, 0x40}, {0x1244, 0x0},
};


struct UsbPhy {
    uint32_t high, highReset, highClock;                                    // USB 2: registers, reset, reference clock
    uint32_t super, superReset, superPhyReset, superPower, superPipe;       // USB 3, or 0
    uint32_t releasePin;                                                    // the pin that lets its repeater go, or 0
};

struct UsbCore {
    const char *name;
    uint32_t base, interrupt, stream;
    uint32_t reset, power, masterSource, utmiSource, auxSource;
    uint32_t clocks[5];                     // cfg_noc, master, aggre, sleep, mock utmi
    uint32_t auxClocks[2];
    unsigned phys;
    UsbPhy phy[2];
};

constexpr uint32_t kGcc = 0x00100000, kTcsr = 0x01fc0000, kTlmm = 0x0f100000;
constexpr uint32_t kNocClocks[] = {0x2d034, 0x2d17c, 0x2d174, 0x2d014};

constexpr UsbCore kUsbCores[] = {
    {"USB-A", 0x0a400000, 307 + 32, 0x1400, 0x17000, 0x17004, 0x1702c, 0x17158, 0x172a0, {0x173cc, 0x17018, 0x173d0, 0x17024, 0x17028}, {0x17288, 0x1728c}, 2,
     {{0x088e1000, 0x1200c, 0x1510c, 0x088e3000, 0x19000, 0x19004, 0x1900c, 0x17290, 0},
      {0x088e2000, 0x12010, 0x15110, 0x088e5000, 0x54000, 0x54004, 0x5400c, 0x17298, 184}}},
    // USB 2 here. Its USB 3 lanes go through a chip that has to know which way up the plug is: A14UsbFast.h.
    {"USB-C 2", 0x0a800000, 357 + 32, 0x1460, 0xa1000, 0xa1004, 0xa102c, 0xa1044, 0, {0xa108c, 0xa1018, 0xa1090, 0xa1024, 0xa1028}, {}, 1,
     {{0x00fd9000, 0x12004, 0x15114, 0, 0, 0, 0, 0, 0}, {}}},
};

enum UsbStep : int {
    kUsbReady, kUsbNoPower, kUsbNoSource, kUsbNoClock, kUsbNoPhyPower, kUsbNoPhyClock, kUsbNoLink, kUsbNoCore, kUsbNoHost
};

template<class Io>
class UsbPower {
    Io &io;
    const UsbCore &core;

    void set(uint32_t at, uint32_t mask, uint32_t value) const { io.write(at, (io.read(at) & ~mask) | value); }
    bool wait(uint32_t at, uint32_t mask, uint32_t value, unsigned ms) const {
        for (unsigned i = 0; i < ms * 10; ++i) {
            if ((io.read(at) & mask) == value) return true;
            io.delay(100);
        }
        return (io.read(at) & mask) == value;
    }
    bool domain(uint32_t offset) const {
        const uint32_t at = kGcc + offset;
        if (io.read(at) & 1) set(at, 1, 0);
        return wait(at + 4, 1u << 16, 1u << 16, 10);
    }
    // A clock source: from the crystal (0), or a fraction of the 600 MHz one.
    bool source(uint32_t offset, uint32_t config) const {
        const uint32_t at = kGcc + offset;
        if ((io.read(at + 4) & 0x371f) == config) return true;
        set(at + 4, 0x371f, config);
        set(at, 0, 1);
        return wait(at, 1, 0, 1);
    }
    bool clock(uint32_t offset) const {
        const uint32_t at = kGcc + offset;
        if (!(io.read(at) & 1)) set(at, 0, 1);
        for (unsigned i = 0; i < 100; ++i) {
            const uint32_t now = io.read(at);
            if (!(now >> 31) || (now >> 28 & 7) == 2) return true;      // on, or its bus looks after it
            io.delay(10);
        }
        return false;
    }
    void pulse(uint32_t first, uint32_t second, unsigned us) const {
        set(kGcc + first, 0, 1);
        if (second) set(kGcc + second, 0, 1);
        (void)io.read(kGcc + first);
        io.delay(us);
        if (second) set(kGcc + second, 1, 0);
        set(kGcc + first, 1, 0);
        (void)io.read(kGcc + first);
        io.delay(us);
    }
    // The quirks of hamoa.dtsi: no sleep of the PHYs on their own.
    void quirks() const {
        for (unsigned i = 0; i < core.phys; ++i) {
            set(core.base + 0xc200 + 4 * i, 1u << 6 | 1u << 8, 0);
            set(core.base + 0xc2c0 + 4 * i, 1u << 17 | 1u << 27, 0);
        }
    }
    void highSpeed(const UsbPhy &phy, bool slowClock = false) const {
        set(kTcsr + phy.highClock, 0, 1);
        if (phy.releasePin) {
            const uint32_t pin = kTlmm + 0x1000 * phy.releasePin;
            io.write(pin + 4, 0);
            set(pin, 0x23f, 0x200);         // a plain output
            io.sleep(1);
            io.write(pin + 4, 2);
            io.sleep(5);
        }
        pulse(phy.highReset, 0, 150);
        for (const PhyField &f : kHighSpeedPhy) {
            uint32_t value = f.value;
            for (const PhyField &slow : kSlowClock) if (slowClock && slow.at == f.at && slow.mask == f.mask) value = slow.value;
            set(phy.high + f.at, f.mask, value);
        }
    }
    UsbStep superSpeed(const UsbPhy &phy) const {
        constexpr uint32_t kPcs = 0x200;
        if (!domain(phy.superPower)) return kUsbNoPhyPower;
        pulse(phy.superReset, phy.superPhyReset, 200);
        if (!source(core.auxSource, 0) || !clock(core.auxClocks[0]) || !clock(core.auxClocks[1])) return kUsbNoPhyClock;
        set(phy.super + kPcs + 0x40, 0, 1);
        bool piped = false;
        for (const PhyValue &v : kUniPhy) {
            if (v.at >= 0xe00 && !piped) set(kGcc + phy.superPipe, 0, 1);     // after the first block: the clock that the PHY makes
            piped = piped || v.at >= 0xe00;
            io.write(phy.super + v.at, v.value);
        }
        set(phy.super + kPcs, 1, 0);
        set(phy.super + kPcs + 0x44, 0, 3);
        return wait(phy.super + kPcs + 0x14, 1u << 6, 0, 20) ? kUsbReady : kUsbNoLink;
    }

public:
    UsbPower(Io &i, const UsbCore &c) : io(i), core(c) {}

    // Whether the registers of the controller can be read: nothing answers there without power and clocks.
    bool answers() const {
        return io.read(kGcc + core.power) >> 31 && !(io.read(kGcc + core.reset) & 1) && !(io.read(kGcc + core.clocks[0]) >> 31) &&
               !(io.read(kGcc + core.clocks[1]) >> 31);
    }
    uint32_t dwc(uint32_t reg) const { return io.read(core.base + reg); }
    // The USB 2 parts once more, as after pulling the plug: their repeater and their own reset.
    void again(bool slowClock) const {
        for (unsigned i = 0; i < core.phys; ++i) highSpeed(core.phy[i], slowClock);
        quirks();
    }
    // The controller's own clock from the USB 2 part: it waits for the clock of the fast part otherwise (dwc3_qcom_select_utmi_clk).
    void slow() const {
        const uint32_t general = core.base + 0xf8808;
        set(general, 0, 1u << 8);
        io.sleep(1);
        set(general, 0, 1u << 0 | 1u << 3);
        io.sleep(1);
        set(general, 1u << 8, 0);
    }
    // Both parts of a USB-A port work without the fast one, so a fast part that does not start only takes its speed.
    UsbStep start(UsbStep (&links)[2]) const { return start(links, [] { return false; }); }
    // other: starts a fast part that is not in kUsbCores, and says whether it runs.
    template<class Fast>
    UsbStep start(UsbStep (&links)[2], Fast &&other) const {
        if (!domain(core.power)) return kUsbNoPower;
        pulse(core.reset, 0, 200);
        if (!source(core.masterSource, 1u << 8 | 5) || !source(core.utmiSource, 0)) return kUsbNoSource;
        for (uint32_t offset : core.clocks) if (!clock(offset)) return kUsbNoClock;
        for (uint32_t offset : kNocClocks) if (!clock(offset)) return kUsbNoClock;
        bool fast = false;
        for (unsigned i = 0; i < core.phys; ++i) {
            highSpeed(core.phy[i]);
            links[i] = core.phy[i].super ? superSpeed(core.phy[i]) : other() ? kUsbReady : kUsbNoLink;
            if (!i) fast = links[i] == kUsbReady;
        }
        if (!fast) slow();
        const uint32_t id = dwc(0xc120);
        if (id >> 16 != 0x5533 && id >> 16 != 0x3331 && id >> 16 != 0x3332) return kUsbNoCore;
        quirks();
        set(core.base + 0xc110, 3u << 12 | 3u << 4, 1u << 12);          // host, real time
        const uint32_t length = dwc(0) & 0xff;
        if (length < 0x20 || length & 3) return kUsbNoHost;
        return wait(core.base + length + 4, 1u << 11, 0, 200) ? kUsbReady : kUsbNoHost;
    }
};

// A port's PORTSC: something is connected, and it asks for a wake. All ones is a controller that does not answer.
// How long the timer that stands in for the missing interrupts waits (A14Ports.cpp), by the time since the last transfer, both in microseconds.
// Most transfers end within a millisecond. macOS has a keyboard, and a mouse receiver with a keyboard in it, repeat its report every 24 ms, and
// 100 us for all of the 20 ms after each of those were 6200 looks a second for as long as it was plugged in. Now a transfer is seen at the latest
// a quarter after its time.
constexpr uint32_t kSoonUs = 100, kAtFirstUs = 1000;
constexpr uint32_t lookAgainUs(uint64_t sinceUs, bool used) {
    if (sinceUs < kAtFirstUs) return kSoonUs;
    const uint64_t most = used ? 4000 : 20000;
    return uint32_t(sinceUs / 4 < most ? sinceUs / 4 : most);
}

constexpr bool portResumes(uint32_t portsc) { return portsc != ~0u && (portsc & 1) && (portsc >> 5 & 15) == 15; }

// Tells when a port needs a new start: something is plugged in, but for four seconds no device came of it. macOS gives up after eight tries in
// nine seconds. Looked at every 200 ms. Two new starts for each plug, eight in all, so that a broken device costs little.
struct Stuck {
    unsigned there = 0, gone = 0, starts = 0, all = 0;
    bool look(bool connected, bool device) {
        if (device) {
            *this = {0, 0, 0, all};
            return false;
        }
        gone = connected ? 0 : gone + 1;
        if (gone > 25) there = starts = 0;                  // out for five seconds
        if (!connected || ++there < 20 || starts >= 2 || all >= 8) return false;
        there = 0;
        ++starts;
        ++all;
        return true;
    }
};

// The chip that turns the USB 2 lines of the second USB-C port into those of a plug, in a power controller (address 10 on the second SPMI
// bus): phy-qcom-eusb2-repeater.c for the SMB2360, through the arbiter of spmi-pmic-arb.c, version 7. The firmware normally leaves it on.
// Answers its status byte in bits 0 to 7 and what it had in its enable register in bits 8 to 15, or -1.
template<class Io>
int usbRepeater(Io &io)
{
    constexpr uint32_t kCore = 0x0c400000, kOwners = 0x0c432000, kWatch = 0x0c440000, kSend = 0x0c500000, kUs = 0xafd;
    const uint32_t first = io.read(kCore + 4) & 0x7ff, count = io.read(kCore + 8) & 0x7ff;
    uint32_t place = 0;
    if (io.read(kCore) >> 28 != 7) return -1;
    for (uint32_t i = first; i < first + count && i < 1024 && !place; ++i) {
        if ((io.read(kCore + 0x2000 + 4 * i) >> 8 & 0xfff) == kUs && !(io.read(kOwners + 4 * (i - first)) & 7)) place = i;
    }
    if (!place) return -1;
    const auto done = [&](uint32_t at) {
        for (unsigned i = 0; i < 100; ++i) {
            const uint32_t status = io.read(at + 8);
            if (status) return status == 1;
            io.delay(10);
        }
        return false;
    };
    const auto get = [&](uint32_t reg) {
        const uint32_t at = kWatch + 0x20 * place;
        io.write(at, 1u << 27 | reg << 4);
        return done(at) ? int(io.read(at + 0x18) & 0xff) : -1;
    };
    const auto put = [&](uint32_t reg, uint32_t value) {
        const uint32_t at = kSend + 0x1000 * place;
        io.write(at + 0x10, value);
        io.write(at, reg << 4);
        return done(at);
    };
    const int on = get(0x46);
    if (on < 0) return -1;
    if (!put(0x46, 0x80) || !put(0x51, 5) || !put(0x54, 3) || !put(0x57, 2)) return -1;
    // eusb2_repeater_set_mode for a host: its clock stays on.
    if (!put(0xe8, 0x40) || !put(0xed, 0x40)) return -1;
    int status = get(8);
    for (unsigned i = 0; i < 20 && status >= 0 && !(status & 0x80); ++i) {
        io.delay(50);
        status = get(8);
    }
    return status < 0 ? -1 : status | on << 8;
}

// The drivers of macOS never write back or drop cached data for USB: on a Mac the bus does it. Here the SMMU (0x15000000) marks the
// controller's traffic as cached and shared, as Linux does: a translation of every address to itself, from the 4 KB table at tablePa.
// Adapted from UniXNU QcomDwc3.cpp (smmuIdentity). Io: read(reg), write(reg, value).
constexpr unsigned kSmmuTableEntries = 512;
inline void smmuCachedTable(uint64_t *table) {
    // 1 GB each, from the start of the memory at 2 GB to 64 GB: valid, any access, inner shareable, used, memory type 0.
    for (unsigned i = 0; i < kSmmuTableEntries; ++i) table[i] = i >= 2 && i < 64 ? uint64_t(i) << 30 | 1u << 10 | 3u << 8 | 1u << 6 | 1 : 0;
}

struct SmmuPlace { uint32_t bank = 0xff, group = 0xff, match = 0, target = 0; };
enum SmmuCached : int { kCachedDone, kCachedOdd, kCachedShared, kCachedNoGroup, kCachedNoBank, kCachedRefused };

// bank: 0xff looks for a free one and sets it up; the next stream takes the same. keep: the stream of the drive that macOS runs from.
template<class Io>
SmmuCached smmuCached(Io &io, uint32_t stream, uint32_t keep, uint64_t tablePa, uint32_t &shared, SmmuPlace &place)
{
    const uint32_t id0 = io.read(0x20), id1 = io.read(0x24), id2 = io.read(0x28), pages = 1u << ((id1 >> 28 & 7) + 1), banks = id1 & 0xff;
    const uint32_t groups = (id0 & 0xff) < 128 ? id0 & 0xff : 128;
    if (id1 >> 31 || !(id0 >> 30 & 1) || banks < 2 || banks > 128 || (pages + banks) << 12 > 0x100000) return kCachedOdd;
    bool used[128] = {};
    uint32_t room = 0xff, found = 0xff;
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t match = io.read(0x800 + 4 * i);
        if (!(match >> 31)) {
            if (room == 0xff) room = i;
            continue;
        }
        const uint32_t target = io.read(0xc00 + 4 * i), any = match >> 16 & 0x7fff;
        if (!(target >> 16 & 3) && (target & 0xff) < banks) used[target & 0xff] = true;
        if ((match ^ stream) & 0x7fff & ~any) continue;
        place.match = match;
        place.target = target;
        // The firmware gave it a place. Fine if that is for this stream alone, never if the drive uses it too.
        if (any || (match & 0x7fff) == keep) return kCachedShared;
        found = i;
    }
    place.group = found != 0xff ? found : room;
    if (place.group == 0xff) return kCachedNoGroup;
    if (shared == 0xff) {
        // The last one is the one that translates nothing (A14Smmu.h).
        uint32_t bank = 0xff;
        for (uint32_t b = banks - 1; b-- > 0 && bank == 0xff;) if (!used[b] && !(io.read((pages + b) << 12) & 1)) bank = b;
        if (bank == 0xff) return kCachedNoBank;
        const uint32_t at = (pages + bank) << 12;
        io.write(at, 0);
        io.write(0x1800 + 4 * bank, 1);                                     // 64-bit tables
        io.write(0x1000 + 4 * bank, 1u << 16 | 0xf << 12 | 3 << 8);         // this table only
        io.write(at + 0x10, (id2 >> 4 & 7) | 7u << 15);
        io.write(at + 0x30, 28 | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23); // 64 GB, 4 KB tables, read through the caches
        io.write(at + 0x20, uint32_t(tablePa));
        io.write(at + 0x24, uint32_t(tablePa >> 32));
        io.write(at + 0x28, 0);
        io.write(at + 0x2c, 0);
        io.write(at + 0x38, 0xff);                                          // memory type 0: cached
        io.write(at + 0x3c, 0);
        io.write(at + 0x610, 0);                                            // forget old translations
        io.write(at + 0x7f0, 0);
        for (unsigned i = 0; i < 1000 && io.read(at + 0x7f4) & 1; ++i) {}
        io.write(at + 0x58, io.read(at + 0x58));                            // and old faults
        io.write(at, 1u | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12);
        if (!(io.read(at) & 1) || io.read(at + 0x20) != uint32_t(tablePa)) return kCachedRefused;
        shared = bank;
    }
    place.bank = shared;
    io.write(0xc00 + 4 * place.group, shared);
    if ((io.read(0xc00 + 4 * place.group) & 0x300ff) != shared) return kCachedRefused;
    if (found == 0xff) io.write(0x800 + 4 * place.group, 1u << 31 | stream);
    return io.read(0x800 + 4 * place.group) == (1u << 31 | stream) ? kCachedDone : kCachedRefused;
}

}  // namespace a14
