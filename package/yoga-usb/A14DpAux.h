// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel's own registers (DPCD), read and written over the DisplayPort AUX channel, and the brightness control among them.
// The panel is a Samsung ATNA40CT06 on DisplayPort controller 3 (Linux: mdss_dp3, 0x0aea0000). The boot firmware has trained the link and
// turned the AUX clock on. The transfer follows Linux's drivers/gpu/drm/msm/dp/dp_aux.c, the brightness drm_edp_backlight_*().
// Nothing here touches the link, the panel's power or the picture. No I/O of its own: tests/a14-backlight.cpp runs it against a model.
#pragma once
#include <stdint.h>

namespace a14 {

// Io: uint32_t read(uint32_t reg), void write(uint32_t reg, uint32_t value), void delay(unsigned us), bool faulted().
// Registers count from the controller's base; the AUX block is at 0x200.
template<class Io> class DpAux {
    static constexpr uint32_t kIntr = 0x20, kCtrl = 0x230, kData = 0x234, kTrans = 0x238, kTimeouts = 0x23c, kLimits = 0x240,
                              kPhyClear = 0x24c, kPhyStatus = 0x2bc;
    static constexpr uint32_t kDone = 1u << 3, kNackDefer = 1u << 12;
    // Each event has three bits: the status, its acknowledgement and its interrupt enable.
    static constexpr uint32_t kErrors = 1u << 6 | 1u << 9 | kNackDefer | 1u << 15 | 1u << 24 | 1u << 27;
    static constexpr uint32_t kEvents = kDone | kErrors | 1u << 18 | 1u << 21, kEnables = kEvents << 2 | 1u << 2;
    static constexpr uint32_t kGo = 1u << 9, kEnable = 1, kReset = 2, kIndexWrite = 1u << 31;
    Io &io;

    void acknowledge(uint32_t enables) { io.write(kIntr, (kEvents << 1) | enables); }
    void reset() {
        const uint32_t control = io.read(kCtrl);
        io.write(kCtrl, control | kReset);
        io.delay(1000);
        io.write(kCtrl, (control & ~kReset) | kEnable);
    }
    bool once(bool reading, uint32_t address, uint8_t *bytes, uint32_t count) {
        const uint32_t enables = io.read(kIntr) & kEnables;
        const uint8_t head[4] = {uint8_t((address >> 16 & 0xf) | (reading ? 0x10 : 0)), uint8_t(address >> 8), uint8_t(address), uint8_t(count - 1)};
        const uint32_t total = 4 + (reading ? 0 : count);
        for (uint32_t i = 0; i < total; ++i)
            io.write(kData, uint32_t(i < 4 ? head[i] : bytes[i - 4]) << 8 | (i ? 0 : kIndexWrite));
        io.write(kTrans, 0);
        (void)io.read(kPhyStatus);
        io.write(kPhyClear, 0x1f);
        io.write(kPhyClear, 0x9f);
        io.write(kPhyClear, 0);
        acknowledge(enables);
        io.write(kTrans, kGo);
        // A reply takes well under a millisecond; the controller gives up by itself after its timeout.
        last = 0;
        for (unsigned waited = 0; waited < 5000 && !(last & (kDone | kErrors)) && !io.faulted(); waited += 20) {
            io.delay(20);
            last = io.read(kIntr) & kEvents;
        }
        acknowledge(enables);
        if ((last & kErrors) || !(last & kDone) || io.faulted()) return false;
        if (!reading) return true;
        io.write(kTrans, io.read(kTrans) & ~kGo);
        io.write(kData, kIndexWrite | 1);
        (void)io.read(kData);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t word = io.read(kData);
            if ((word >> 16 & 0xff) != i) return false;
            bytes[i] = uint8_t(word >> 8);
        }
        return !io.faulted();
    }
    bool transfer(bool reading, uint32_t address, uint8_t *bytes, uint32_t count) {
        if (!count || count > 16) return false;
        for (unsigned tries = 0; tries < 5 && !io.faulted(); ++tries) {
            if (once(reading, address, bytes, count)) return true;
            ++failures;
            // "Not yet" from the panel only needs a pause. Anything else may have left the channel stuck.
            if (!(last & kNackDefer)) reset();
            io.delay(500);
        }
        return false;
    }

public:
    uint32_t last = 0, failures = 0;   // the events of the last transfer, and the attempts that failed

    constexpr explicit DpAux(Io &i) : io(i) {}
    void prepare() {
        io.write(kTimeouts, 0xffff);
        io.write(kLimits, 0xffff);
        const uint32_t control = io.read(kCtrl);
        if (!(control & kEnable)) io.write(kCtrl, control | kEnable);
    }
    uint32_t control() { return io.read(kCtrl); }
    bool read(uint32_t address, uint8_t *bytes, uint32_t count) { return transfer(true, address, bytes, count); }
    bool write(uint32_t address, const uint8_t *bytes, uint32_t count) {
        uint8_t copy[16];
        if (count > sizeof copy) return false;
        for (uint32_t i = 0; i < count; ++i) copy[i] = bytes[i];
        return transfer(false, address, copy, count);
    }
};

template<class Io> class PanelBrightness {
    static constexpr uint32_t kCaps = 0x700, kDisplayControl = 0x720, kMode = 0x721, kLevel = 0x722, kBitCount = 0x724;
    DpAux<Io> &aux;
    bool two = false, ours = false;

public:
    uint8_t caps[4] = {}, mode = 0, bits[3] = {};
    uint32_t most = 0;       // the brightest level
    uint32_t level = 0;      // what the panel shows now
    const char *problem = "";

    constexpr explicit PanelBrightness(DpAux<Io> &a) : aux(a) {}
    // Only reads.
    bool open() {
        uint8_t now[2] = {};
        if (!aux.read(kCaps, caps, 4)) { problem = "no answer"; return false; }
        if (!(caps[2] & 2)) { problem = "no brightness register"; return false; }
        if (!aux.read(kMode, &mode, 1) || !aux.read(kBitCount, bits, 3)) { problem = "no brightness state"; return false; }
        two = caps[2] & 4;
        uint32_t count = bits[0] & 0x1f;
        const uint32_t least = bits[1] & 0x1f, limit = bits[2] & 0x1f;
        if (least <= limit && count < least) count = least;
        if (count < 6 || count > (two ? 16u : 8u)) count = two ? 16 : 8;
        most = (1u << count) - 1;
        if (!aux.read(kLevel, now, two ? 2 : 1)) { problem = "no brightness level"; return false; }
        // The level counts only when the panel follows it; otherwise it is at its brightest.
        const uint32_t stored = two ? uint32_t(now[0]) << 8 | now[1] : now[0];
        level = (mode & 0x83) == 2 && stored <= most ? stored : most;
        return true;
    }
    bool set(uint32_t value) {
        if (!most) return false;
        if (value > most) value = most;
        const uint8_t bytes[2] = {uint8_t(two ? value >> 8 : value), uint8_t(value)};
        if (!aux.write(kLevel, bytes, two ? 2 : 1)) return false;
        if (!ours) {
            // From now on the panel follows its brightness register. The level is there already, so nothing flashes.
            const uint8_t follow = uint8_t((mode & ~0x83) | 2);
            if (follow != mode && !aux.write(kMode, &follow, 1)) return false;
            uint8_t control = 0;
            if ((caps[1] & 4) && aux.read(kDisplayControl, &control, 1) && !(control & 1)) {
                control |= 1;
                if (!aux.write(kDisplayControl, &control, 1)) return false;
            }
            ours = true;
        }
        level = value;
        return true;
    }
};

// macOS asks for luminance in nits, as signed 16.16. An OLED panel's luminance follows its level in proportion. kMostNits is the panel's
// specified SDR brightness and sets only the slider's scale. The least level stays readable, so the screen can never be turned off here.
struct Nits {
    static constexpr uint32_t kMost = 400, kLeast = 2;
    static constexpr uint32_t leastLevel(uint32_t most) { const uint32_t v = (most * kLeast + kMost / 2) / kMost; return v ? v : 1; }
    static constexpr uint32_t toLevel(int32_t fixed, uint32_t most) {
        const uint32_t least = leastLevel(most);
        if (fixed <= 0) return least;
        const uint64_t level = (uint64_t(uint32_t(fixed)) * most + (uint64_t(kMost) << 15)) / (uint64_t(kMost) << 16);
        return level < least ? least : level > most ? most : uint32_t(level);
    }
    static constexpr uint32_t milli(uint32_t level, uint32_t most) { return uint32_t(uint64_t(level) * kMost * 1000 / most); }
    // The slider's 16 steps, signed 16.16: 2 nits, then a curve with exponent 2.2, which looks even to the eye.
    static constexpr int32_t kTable[17] = {131072, 189591, 399956, 787166, 1366539, 2149592,
                                           3145687, 4362771, 5807786, 7486917, 9405754, 11569411,
                                           13982603, 16649717, 19574853, 22761867, 26214400};
};

}  // namespace a14
