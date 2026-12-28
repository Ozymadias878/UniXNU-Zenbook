// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "A14UsbPower.h"

// The 5 Gbit/s part of the second USB-C port: phy-qcom-qmp-combo.c with the values for the X1, and ps883x.c for the chip between the PHY and the
// plug. Both have to know which way up the plug is, which a pin tells (orientation-gpios of x1-asus-zenbook-a14.dtsi), so this looks at it while the
// port runs. Without the hardware itself: tests/a14-ports-fast.cpp. Io: as in A14UsbPower.h. I2c: write(address, bytes, count) and
// writeRead(address, bytes, count, bytes, count), as in A14HidI2c.h.
namespace a14 {

inline constexpr PhyValue kFastSerdes[] = {
    {0xc0, 0x1}, {0xcc, 0x62}, {0xd0, 0x2}, {0x60, 0xc2}, {0x64, 0x3}, {0x0, 0xc2}, {0x4, 0x3}, {0xe8, 0xa}, {0x70, 0x2}, {0x10, 0x2}, {0x74, 0x16},
    {0x14, 0x16}, {0x78, 0x36}, {0x18, 0x36}, {0x110, 0x1a}, {0x120, 0x4}, {0x124, 0x4}, {0x80, 0x8}, {0x84, 0x1a}, {0x20, 0x16}, {0x24, 0x41},
    {0x88, 0x82}, {0x8c, 0x0}, {0x28, 0x82}, {0x2c, 0x0}, {0x90, 0x55}, {0x94, 0x55}, {0x98, 0x3}, {0x30, 0x55}, {0x34, 0x55}, {0x38, 0x3},
    {0x140, 0x14}, {0xa8, 0xba}, {0xac, 0x0}, {0x48, 0xba}, {0x4c, 0x0}, {0x3c, 0x13}, {0x9c, 0x0}, {0x7c, 0xa}, {0x1c, 0x4}, {0x170, 0xa0},
    {0x174, 0x76}, {0xf4, 0xf}, {0xf8, 0xf}, {0xa0, 0x20}, {0x40, 0x20}, {0x148, 0x0}, {0x158, 0x1}, {0x17c, 0xa}, {0xbc, 0xa}};
inline constexpr PhyValue kFastSend[] = {{0x78, 0x5}, {0x7c, 0x50}, {0x80, 0x50}, {0x30, 0x1f}, {0x34, 0xa}};
inline constexpr PhyValue kFastReceive[] = {
    {0x14c, 0x4}, {0x154, 0xe}, {0x148, 0x0}, {0x2b8, 0xc3}, {0x2bc, 0xc3}, {0x2c0, 0xd8}, {0x2c4, 0x9e}, {0x2c8, 0x36}, {0x2cc, 0xb6},
    {0x2d0, 0x64}, {0x2d4, 0xd6}, {0x2d8, 0xee}, {0x2dc, 0x18}, {0x2e0, 0x9a}, {0x2e4, 0x4}, {0x2e8, 0x36}, {0x2ec, 0xe3}, {0x94, 0x0}, {0x9c, 0x80},
    {0x30c, 0x2f}, {0x194, 0x8}, {0x20, 0x15}, {0x23c, 0xd0}, {0x240, 0x48}, {0x27c, 0xa}, {0xa0, 0x7c}, {0xe0, 0x0}, {0xe8, 0x4}, {0x298, 0x88},
    {0xb4, 0x45}, {0x10c, 0xd}, {0x8, 0x9}, {0x18, 0x5}, {0x1dc, 0x2f}, {0x310, 0x14}};
inline constexpr PhyValue kFastCoding[] = {
    {0x190, 0xe7}, {0x194, 0x3}, {0xc4, 0xc4}, {0xc8, 0x89}, {0xcc, 0x20}, {0xd8, 0x13}, {0xdc, 0x21}, {0x188, 0x55}, {0x1b0, 0xa}, {0x1c0, 0xd4},
    {0x1c4, 0x30}, {0x1d0, 0xc}, {0x1dc, 0x4b}, {0x1ec, 0x10}, {0x318, 0xf8}, {0x33c, 0x7}};

enum FastStep : int { kFastReady, kFastNoPower, kFastNoClock, kFastNoLock, kFastNoBus, kFastNoChip, kFastRefused };

template<class Io, class I2c>
class UsbFast {
public:
    static constexpr uint32_t kPhy = 0x00fda000, kChip = 8;
    static constexpr uint32_t kUpsideDown = 123, kReset = 176, k3300 = 186, k1150 = 188, k1800 = 175, kData = 14, kClock = 15;     // pins

private:
    static constexpr uint32_t kCoding = kPhy + 0x1400;
    Io &io;
    I2c &i2c;
    void set(uint32_t at, uint32_t mask, uint32_t value) const { io.write(at, (io.read(at) & ~mask) | value); }
    bool wait(uint32_t at, uint32_t mask, uint32_t value) const {
        for (unsigned i = 0; i < 200; ++i) {
            if ((io.read(at) & mask) == value) return true;
            io.delay(100);
        }
        return false;
    }
    bool source(uint32_t offset) const {                    // from the crystal
        const uint32_t at = kGcc + offset;
        if (io.read(at + 4) & 0x371f) {
            set(at + 4, 0x371f, 0);
            set(at, 0, 1);
        }
        return wait(at, 1, 0);
    }
    bool clock(uint32_t offset) const {
        set(kGcc + offset, 0, 1);
        return wait(kGcc + offset, 1u << 31, 0);
    }
    static constexpr uint32_t pin(uint32_t number) { return kTlmm + 0x1000 * number; }
    bool high(uint32_t number) const { return (io.read(pin(number)) & 0x23c) == 0x200 && io.read(pin(number) + 4) & 2; }
    void drive(uint32_t number, bool up) const {
        io.write(pin(number) + 4, up ? 2 : 0);
        set(pin(number), 0x23f, 0x200);                     // a plain output
    }
    bool put(uint8_t reg, uint8_t value) {
        const uint8_t bytes[2] = {reg, value};
        return i2c.write(kChip, bytes, 2);
    }
    bool get(uint8_t reg, uint8_t &value) { return i2c.writeRead(kChip, &reg, 1, &value, 1); }
    // "Something is there, with USB 3", this way or the other, and neither a screen nor Thunderbolt.
    bool chip(bool turned) {
        const uint8_t wanted = uint8_t(1 | turned << 1 | 1 << 5);
        if (!put(0, wanted) || !put(1, 0) || !put(2, 0)) return false;
        io.sleep(30);
        return get(0, state) && state == wanted;
    }

public:
    uint8_t state = 0;                                      // the chip's, for the log
    bool turned = false;                                    // the way that both are set to
    unsigned turns = 0;

    UsbFast(Io &i, I2c &c) : io(i), i2c(c) {}
    bool upsideDown() const { return io.read(pin(kUpsideDown) + 4) & 1; }

    // Seventh engine of the first block (i2c7). Its registers answer only once this is true.
    bool bus() const {
        set(kGcc + 0x52020, 0, 0xfu << 6 | 1u << 17);
        constexpr uint32_t clocks[] = {0x23000, 0x23004, 0x23008, 0x23018, 0x4289c}, pins[] = {kData, kClock};
        for (const uint32_t offset : clocks) {
            bool on = false;
            for (unsigned i = 0; i < 200 && !on; ++i) {
                const uint32_t now = io.read(kGcc + offset);
                on = !(now >> 31) || (offset != 0x4289c && now & 2);        // bit 1: its bus looks after it
                if (!on) io.delay(50);
            }
            if (!on) return false;
        }
        for (const uint32_t number : pins) {
            if ((io.read(pin(number)) >> 2 & 0xf) != 2) set(pin(number), 0x23f, 1u << 13 | 2u << 2 | 3);
        }
        return source(0x428a8);
    }
    // The chip's power, in the order of ps883x_retimer_probe. One that the firmware left on is not restarted.
    FastStep wake(bool again = false) {
        const bool on = !again && high(k3300) && high(k1150) && high(k1800) && high(kReset);
        if (!on || !get(0, state) || !(state & 1)) {
            drive(kReset, false);
            drive(k3300, true);
            io.sleep(5);
            drive(k1150, true);
            drive(k1800, true);
            io.sleep(10);
            drive(kReset, true);
            io.sleep(60);
            if (!get(0, state)) return kFastNoChip;
        }
        return kFastReady;
    }
    // qmp_combo_com_init and qmp_combo_usb_power_on, for USB alone.
    FastStep lanes(bool other) {
        turned = other;
        set(kTcsr + 0x15120, 0, 1);
        if (io.read(kGcc + 0x2a024) & 1) set(kGcc + 0x2a024, 1, 0);
        if (!wait(kGcc + 0x2a028, 1u << 16, 1u << 16)) return kFastNoPower;
        for (uint32_t on = 2; on--;) {
            set(kGcc + 0x2a000, 1, on);
            set(kGcc + 0x2a010, 1, on);
            (void)io.read(kGcc + 0x2a010);
            io.delay(200);
        }
        if (!source(0xa1074) || !clock(0xa1060) || !clock(0xa1064)) return kFastNoClock;
        set(kGcc + 0xa106c, 3, 0);                          // the clock that the PHY makes
        set(kGcc + 0xa1070, 3, 0);
        set(kGcc + 0xa1068, 0, 1);
        set(kPhy + 0x08, 0, 1);
        set(kPhy + 0x1c, 0, 0x3f);
        io.write(kPhy + 0x10, 2 | uint32_t(turned));
        io.write(kPhy + 0x00, 1);                           // USB 3 only
        set(kPhy + 0x1c, 3u << 2, 0);
        set(kPhy + 0x0c, 3, 0);
        set(kPhy + 0x04, 1, 0);
        set(kCoding + 0x40, 0, 1);
        for (const PhyValue &v : kFastSerdes) io.write(kPhy + 0x1000 + v.at, v.value);
        for (uint32_t half = 0x400; half <= 0xa00; half += 0x600) for (const PhyValue &v : kFastSend) io.write(kPhy + half + v.at, v.value);
        for (uint32_t half = 0x600; half <= 0xc00; half += 0x600) for (const PhyValue &v : kFastReceive) io.write(kPhy + half + v.at, v.value);
        for (const PhyValue &v : kFastCoding) io.write(kCoding + v.at, v.value);
        set(kCoding, 1, 0);
        set(kCoding + 0x44, 0, 3);
        return wait(kCoding + 0x14, 1u << 6, 0) ? kFastReady : kFastNoLock;
    }
    // Everything, before the controller starts. The bus has to be ready.
    FastStep start() {
        const bool other = upsideDown();
        FastStep step = wake();
        if (!step) step = lanes(other);
        if (!step && !chip(other)) step = kFastRefused;
        return step;
    }
    // Whether the plug lies the other way now. The pin rests at "normal", so only a plug that is upside down makes this true, and its removal.
    bool moved() const { return upsideDown() != turned; }
    FastStep turn() {
        ++turns;
        const FastStep step = lanes(!turned);
        return step ? step : chip(turned) ? kFastReady : kFastRefused;
    }
    // For DisplayPort instead (ps883x_set): the chip only, A14HdmiLink.h has the PHY. pins: 3 all four lanes, 5 the same with a cable that ends in a
    // DisplayPort plug, 4 two lanes and USB 3. Linux knows no others here.
    FastStep screen(bool other, uint32_t pins, bool again = false) {
        if (pins < 3 || pins > 5) return kFastRefused;
        const FastStep step = wake(again);
        if (step) return step;
        const uint8_t wanted = uint8_t(1 | other << 1 | (pins == 4 ? 1 << 5 : 0)), kind = pins == 5 ? 0x81 : 0x87;
        if (!put(0, wanted) || !put(1, kind) || !put(2, 0)) return kFastRefused;
        io.sleep(30);
        return get(0, state) && state == wanted ? kFastReady : kFastRefused;
    }
    // After a screen, as Linux leaves the chip. With 0 in its first register, wake() would reset it the next time.
    void rest() {
        (void)put(0, 1);
        (void)put(1, 0);
        (void)put(2, 0);
    }
    // The first registers, for the log.
    unsigned look(uint8_t *to, unsigned count) {
        unsigned good = 0;
        for (unsigned i = 0; i < count; ++i) good += get(uint8_t(i), to[i] = 0);
        return good;
    }
    // Nothing to be seen for a device but USB 2.
    void hide() {
        (void)put(0, 0);
        (void)put(1, 0);
    }
};

}  // namespace a14
