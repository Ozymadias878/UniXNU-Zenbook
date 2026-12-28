// SPDX-License-Identifier: GPL-2.0-only
// The PCIe link of the A14's internal drive (PCIe6a, four lanes), from power to a drive whose registers answer. Follows Linux 7.0:
// pcie-qcom.c (2.7.0), pcie-designware*.c, phy-qcom-qmp-pcie.c, gcc-x1e80100.c, tcsrcc-x1e80100.c, hamoa.dtsi, x1-asus-zenbook-a14.dtsi.
// Nothing here reaches the drive's data: it sets up the way to its registers, and NvmeReadOnly.h decides what is sent there.
//
// The PHY of this chip (qcom,x1p42100-qmp-gen4x4-pcie-phy) has no settings in Linux, which keeps those of the firmware and so does this:
// the reset that would erase them (GCC_PCIE_6A_PHY_BCR) is never touched, and a PHY without settings ends the start.
// A block's registers are touched only once its power and clocks report on, as a read of a block without a clock hangs the machine.
//
// Io: read(address), write(address, value), answers(address, value), sleep(ms), delay(us), say(text) before each step.
#pragma once
#include <stdint.h>

namespace a14 {

constexpr uint32_t kNvmeGcc = 0x00100000, kNvmeTcsr = 0x01fd5000, kNvmeTlmm = 0x0f100000, kNvmeParf = 0x01bf8000, kNvmePhy = 0x01bfc000,
                   kNvmeRoot = 0x70000000, kNvmeAtu = 0x70001000, kNvmeConfig = 0x70100000, kNvmeSpace = 0x70300000, kNvmeSpaceBytes = 0x3d00000;
constexpr uint32_t kNvmeMsiLine = 773;      // of the shared interrupts
constexpr uint32_t kNvmeMsiStatus = kNvmeRoot + 0x830, kNvmeMsiEnable = kNvmeRoot + 0x828;

enum NvmeLinkStep { kLinkReady, kLinkNoPower, kLinkNoClock, kLinkNoSettings, kLinkPhySilent, kLinkRootSilent, kLinkDown, kLinkNoDrive,
                    kLinkNotNvme, kLinkNoRoom };

template<class Io>
class NvmeLink {
    static constexpr uint32_t kOff = 1u << 31;                                              // of a clock
    static constexpr uint32_t kDomain = 0x31004, kPhyDomain = 0x8e000;                      // bit 0 off, bit 31 is on
    static constexpr uint32_t kReset = 0x31000, kLinkDownReset = 0xac014, kPhySoftReset = 0xac020;
    static constexpr uint32_t kAuxSource = 0x3108c, kRateSource = 0x31070, kPipeSource = 0x31088;
    static constexpr uint32_t kClocks[] = {0x31038, 0x31034, 0x3101c, 0x31018, 0x3105c, 0x31044, 0x10030, 0x10018};
    static constexpr uint32_t kVotes[][2] = {{0x52018, 0x1ffu << 20}, {0x52000, 1u << 20}, {0x52028, 1u << 12}};
    static constexpr unsigned kSupplyPin = 18, kResetPin = 152, kClockPin = 153, kWakePin = 154;
    Io &io;

    uint32_t get(uint32_t at) { return io.read(at); }
    void set(uint32_t at, uint32_t bits) { io.write(at, io.read(at) | bits); }
    void clear(uint32_t at, uint32_t bits) { io.write(at, io.read(at) & ~bits); }
    void change(uint32_t at, uint32_t mask, uint32_t value) { io.write(at, (io.read(at) & ~mask) | value); }
    uint32_t gcc(uint32_t reg) { return get(kNvmeGcc + reg); }

    // Pull in bits 0-1 (3 up), function in 2-5, output in bit 9. A pin with bit 11 set belongs to another processor while bit 12 is clear.
    void pin(unsigned number, uint32_t config, int level)
    {
        const uint32_t at = kNvmeTlmm + 0x1000 * number;
        if (get(at) & 1u << 11) config |= 1u << 12;
        if (level >= 0) io.write(at + 4, level ? 2 : 0);
        io.write(at, config);
    }
    void pulse(uint32_t reg)
    {
        set(kNvmeGcc + reg, 1);
        io.delay(1000);
        clear(kNvmeGcc + reg, 1);
        io.delay(1000);
    }
    bool powered() { return gcc(kDomain) & gcc(kPhyDomain) & 1u << 31; }
    bool clocked()
    {
        for (uint32_t reg : kClocks) if (gcc(reg) & kOff) { stopped = reg; return false; }
        return true;
    }
    void vote() { for (const auto &v : kVotes) set(kNvmeGcc + v[0], v[1]); }
    void region(unsigned index, uint32_t from, uint32_t bytes, uint32_t to, uint32_t type)
    {
        const uint32_t at = kNvmeAtu + 0x200 * index;
        io.write(at + 4, 0);
        io.write(at + 0x08, from);
        io.write(at + 0x0c, 0);
        io.write(at + 0x10, from + bytes - 1);
        io.write(at + 0x20, 0);
        io.write(at + 0x14, to);
        io.write(at + 0x18, 0);
        io.write(at, type);
        io.write(at + 4, 1u << 31);
        for (unsigned i = 0; i < 100 && !(get(at + 4) & 1u << 31); ++i) io.delay(10);
    }
    uint32_t extended(uint32_t wanted)      // of the root port
    {
        uint32_t at = 0x100;
        for (unsigned guard = 0; at >= 0x100 && guard < 64; ++guard) {
            const uint32_t head = get(kNvmeRoot + at);
            if (!head || head == ~0u) break;
            if ((head & 0xffff) == wanted) return at;
            at = head >> 20 & 0xffc;
        }
        return 0;
    }

    // dw_pcie_setup_rc and qcom_pcie_common_set_equalization, as far as this link needs them. speed: 1 for 2.5 GT/s, 3 for 8.
    void rootPort(uint32_t speed)
    {
        set(kNvmeRoot + 0x8bc, 1);                                      // the read-only registers take writes
        change(kNvmeRoot + 0x7c, 0x3ff, 4u << 4 | speed);               // what the link can do: lanes and speed
        change(kNvmeRoot + 0xa0, 0xf, speed);
        change(kNvmeRoot + 0x710, 0x3fu << 16 | 1u << 7, 7u << 16 | 1u << 5);
        change(kNvmeRoot + 0x80c, 0x1fu << 8, 1u << 8);
        io.write(kNvmeRoot + 0x10, 0);
        io.write(kNvmeRoot + 0x14, 0);
        change(kNvmeRoot + 0x3c, 0xff00, 0x100);
        change(kNvmeRoot + 0x08, 0xffff0000, 0x06040000);               // a bridge
        if (speed >= 3) {
            change(kNvmeRoot + 0x890, 3u << 24 | 1, 0);
            change(kNvmeRoot + 0x8ac, 0x3ffff, 5u << 14 | 5u << 10 | 0xdu << 5 | 1);
            change(kNvmeRoot + 0x8a8, 1u << 24 | 0xffffu << 8 | 0x1f, 0);
            if (const uint32_t cap = extended(0x19)) {                  // the presets of the four lanes
                io.write(kNvmeRoot + cap + 0x0c, 0x55555555);
                io.write(kNvmeRoot + cap + 0x10, 0x55555555);
            }
        }
        set(kNvmeRoot + 0x80c, 1u << 17);
        clear(kNvmeRoot + 0x8bc, 1);
    }

public:
    uint32_t stopped = 0;           // the clock that stays off, for the log
    uint32_t drive = 0, bar = 0, barBytes = 0, pcieCap = 0, msiCap = 0, msixCap = 0;
    explicit NvmeLink(Io &i) : io(i) {}

    uint32_t state() { return get(kNvmeRoot + 0x728) & 0x3f; }
    bool up() { return (get(kNvmeRoot + 0x72c) & 1u << 4) && state() == 0x11; }
    uint32_t speed() { return get(kNvmeRoot + 0x80) >> 16 & 0xf; }
    uint32_t lanes() { return get(kNvmeRoot + 0x80) >> 20 & 0x3f; }
    uint32_t report(unsigned i)     // for the log: power, clocks, votes
    {
        constexpr uint32_t regs[] = {kDomain, kPhyDomain, 0x31038, 0x3101c, 0x31050, 0x52018, 0x52000, 0x52028};
        return i < 8 ? gcc(regs[i]) : 0;
    }

    // The firmware may have left the link running. Then nothing has to be switched.
    bool runs()
    {
        if (!powered() || ((gcc(kDomain) | gcc(kPhyDomain)) & 1) || !clocked()) return false;
        uint32_t id = 0;
        return io.answers(kNvmeRoot, id) && id != ~0u && id && up();
    }

    NvmeLinkStep start(uint32_t speed)
    {
        io.say("pins");
        pin(kResetPin, 1u << 9, 0);
        pin(kClockPin, 1u << 2 | 3, -1);
        pin(kWakePin, 3, -1);
        pin(kSupplyPin, 1u << 9, 1);                    // on since the firmware, and stays on
        io.sleep(50);

        io.say("power domains and clocks");
        clear(kNvmeGcc + kDomain, 1);
        clear(kNvmeGcc + kPhyDomain, 1);
        for (unsigned i = 0; i < 200 && !powered(); ++i) io.delay(50);
        if (!powered()) return kLinkNoPower;
        io.write(kNvmeGcc + kAuxSource + 4, 0);         // the 19.2 MHz crystal
        set(kNvmeGcc + kAuxSource, 1);
        io.write(kNvmeGcc + kRateSource + 4, 6u << 8 | 5);  // 100 MHz
        set(kNvmeGcc + kRateSource, 1);
        for (unsigned i = 0; i < 100 && ((gcc(kAuxSource) | gcc(kRateSource)) & 1); ++i) io.delay(100);
        vote();
        set(kNvmeTcsr + 0x12c, 1);                      // the reference clock
        io.delay(500);
        if (!clocked()) return kLinkNoClock;

        io.say("PHY settings");
        uint32_t started = 0;
        if (!io.answers(kNvmePhy + 0x1244, started)) return kLinkPhySilent;
        if ((started & 3) != 3 || (get(kNvmePhy + 0x1240) & 3) != 3) return kLinkNoSettings;

        io.say("controller");
        clear(kNvmeParf + 0x1b0, 1u << 8);
        pulse(kReset);
        pulse(kLinkDownReset);
        io.write(kNvmeParf + 0x1000, 4);                // a root port
        clear(kNvmeParf + 0x40, 1);
        io.write(kNvmeParf + 0x350, kNvmeRoot);
        io.write(kNvmeParf + 0x354, 0);
        io.write(kNvmeParf + 0x634, kNvmeAtu);
        io.write(kNvmeParf + 0x638, 0);
        io.write(kNvmeParf + 0x358, 0);
        io.write(kNvmeParf + 0x35c, 0x80000000);
        clear(kNvmeParf + 0x00, 1u << 29);
        set(kNvmeParf + 0x174, 1u << 4);
        clear(kNvmeParf + 0x20, 1u << 5);
        set(kNvmeParf + 0x1a8, 1u << 31);

        io.say("PHY");
        set(kNvmeGcc + kPhySoftReset, 1);               // keeps the settings
        io.delay(300);
        change(kNvmeGcc + kPipeSource, 3, 0);           // the PHY's own clock
        clear(kNvmeGcc + kPhySoftReset, 1);
        for (unsigned i = 0; i < 200 && (get(kNvmePhy + 0x1214) & 1u << 7); ++i) io.delay(100);
        if (get(kNvmePhy + 0x1214) & 1u << 7) return kLinkPhySilent;

        io.say("link");
        uint32_t id = 0;
        if (!io.answers(kNvmeRoot, id) || !id || id == ~0u) return kLinkRootSilent;
        rootPort(speed);
        io.sleep(100);
        pin(kResetPin, 1u << 9, 1);
        io.sleep(5);
        set(kNvmeParf + 0x1b0, 1u << 8);
        for (unsigned ms = 0; ms < 1000 && !up(); ++ms) io.sleep(1);
        if (!up()) return kLinkDown;
        io.sleep(100);
        return kLinkReady;
    }

    // Gives the drive its place in memory. Nothing is allowed to reach memory yet: enable() does that.
    NvmeLinkStep open()
    {
        io.say("the drive's configuration");
        drive = bar = barBytes = pcieCap = msiCap = msixCap = 0;
        change(kNvmeRoot + 0x18, 0xffffff, 0x010100);
        region(0, kNvmeConfig, 0x100000, 1u << 24, 4);  // bus 1, device 0
        const uint32_t c = kNvmeConfig;
        for (unsigned ms = 0; ms < 5000; ms += 20) {
            if (io.answers(c, drive) && drive && drive != ~0u && (drive & 0xffff) != 1) break;
            drive = 0;
            io.sleep(20);
        }
        if (!drive) return kLinkNoDrive;
        if (get(c + 8) >> 8 != 0x010802) return kLinkNotNvme;
        io.write(c + 4, 1u << 10);                      // off, status bits left alone
        uint8_t at = uint8_t(get(c + 0x34)) & 0xfc;
        for (unsigned guard = 0; at >= 0x40 && guard < 48; ++guard) {
            const uint32_t head = get(c + at);
            if (uint8_t(head) == 0x10) pcieCap = at;
            if (uint8_t(head) == 0x05) msiCap = at;
            if (uint8_t(head) == 0x11) msixCap = at;
            at = uint8_t(head >> 8) & 0xfc;
        }
        io.write(c + 0x10, ~0u);
        const uint32_t mask = get(c + 0x10);
        barBytes = ~(mask & ~15u) + 1;
        if (!pcieCap || (mask & 1) || barBytes < 0x2000 || barBytes > kNvmeSpaceBytes / 2 || (barBytes & (barBytes - 1))) return kLinkNoRoom;
        bar = (kNvmeSpace + barBytes - 1) & ~(barBytes - 1);
        io.write(c + 0x10, bar);
        if ((mask & 6) == 4) io.write(c + 0x14, 0);
        region(1, kNvmeSpace, kNvmeSpaceBytes, kNvmeSpace, 0);
        io.write(kNvmeRoot + 0x20, ((kNvmeSpace + kNvmeSpaceBytes - 1) & 0xfff00000) | (kNvmeSpace >> 16 & 0xfff0));
        change(kNvmeRoot + 4, 0xffff, 0x106);
        // Packets of 128 bytes at both ends, requests of 512, and no accesses that pass by the processor's caches.
        change(kNvmeRoot + 0x78, 0xffff, 2u << 12);
        change(c + pcieCap + 8, 0xffff, 2u << 12);
        clear(c + pcieCap + 0x10, 3);                   // no sleeping link
        clear(kNvmeRoot + 0x80, 3);
        io.write(c + 4, 1u << 10 | 2);
        return kLinkReady;
    }

    // Interrupts: the drive writes to `address`, which the controller takes for itself instead of memory. False: the driver has to look by
    // itself.
    bool interrupts(uint64_t address)
    {
        const uint32_t c = kNvmeConfig, low = uint32_t(address), high = uint32_t(address >> 32);
        io.write(kNvmeRoot + 0x820, low);
        io.write(kNvmeRoot + 0x824, high);
        io.write(kNvmeMsiStatus, ~0u);
        io.write(kNvmeRoot + 0x82c, 0);
        io.write(kNvmeMsiEnable, 1);
        const uint32_t head = msiCap ? get(c + msiCap) : 0;
        if (msiCap && (!high || head & 1u << 23)) {
            io.write(c + msiCap + 4, low);
            if (head & 1u << 23) io.write(c + msiCap + 8, high);
            change(c + msiCap + (head & 1u << 23 ? 12 : 8), 0xffff, 0);
            if (msixCap) clear(c + msixCap, 1u << 31);
            change(c + msiCap, 7u << 20, 1u << 16);     // one message
            return true;
        }
        if (!msixCap) return false;
        const uint32_t table = get(c + msixCap + 4), at = table & ~7u;
        if ((table & 7) || at + 16 > barBytes) return false;
        change(c + msixCap, 1u << 30, 1u << 31);
        io.write(bar + at, low);
        io.write(bar + at + 4, high);
        io.write(bar + at + 8, 0);
        io.write(bar + at + 12, 0);
        return true;
    }

    void enable() { io.write(kNvmeConfig + 4, 1u << 10 | 6); }      // the drive may reach memory
    void disable() { io.write(kNvmeMsiEnable, 0); if (drive) io.write(kNvmeConfig + 4, 1u << 10); }

    // Back to what start() begins with, after disable(): the drive in reset, the link, its clocks and its power off. The drive keeps its
    // supply, the PHY its settings, and the bus clocks that other links may use stay on. From here on none of these blocks may be read.
    void stop()
    {
        pin(kResetPin, 1u << 9, 0);
        io.delay(1000);
        clear(kNvmeParf + 0x1b0, 1u << 8);
        set(kNvmeGcc + kPhySoftReset, 1);
        change(kNvmeGcc + kPipeSource, 3, 2);           // the crystal instead of the PHY's clock
        clear(kNvmeGcc + kVotes[0][0], kVotes[0][1]);   // the clocks of this link only
        clear(kNvmeTcsr + 0x12c, 1);
        io.delay(500);
        set(kNvmeGcc + kDomain, 1);
        set(kNvmeGcc + kPhyDomain, 1);
    }
};

}  // namespace a14
