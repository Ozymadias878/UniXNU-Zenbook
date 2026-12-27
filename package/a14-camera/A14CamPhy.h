// SPDX-License-Identifier: GPL-2.0-only
// The receiver of the camera's lanes (CSIPHY 4, a 4 nm two-phase D-PHY), after Linux phy-qcom-mipi-csi2-3ph-dphy.c: its reset, its
// version, and its lanes on and off. Io supplies read(reg), write(reg, value), delay(us) and sleep(ms). The common registers start at 0x1000.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Io> struct CamPhy {
    Io &io;
    // kind: 1 takes the settle count in place of the value, 2 waits a microsecond after it.
    struct Lane { uint16_t reg; uint8_t value, kind; };
    // Linux lane_regs_x1e80100 without its skew calibration lines, which Linux does not write either.
    static constexpr Lane kLanes[] = {
        {0x1014, 0xd5, 0}, {0x101c, 0x7a, 0}, {0x1018, 0x01, 0}, {0x0094, 0x00, 0}, {0x00a0, 0x00, 0}, {0x0090, 0x0f, 0},
        {0x0098, 0x08, 0}, {0x0094, 0x07, 2}, {0x0030, 0x00, 0}, {0x0000, 0x8e, 0}, {0x0038, 0xfe, 0}, {0x002c, 0x01, 0},
        {0x0034, 0x0f, 0}, {0x001c, 0x0a, 0}, {0x0014, 0x60, 0}, {0x003c, 0xb8, 0}, {0x0004, 0x0c, 0}, {0x0020, 0x00, 0},
        {0x0008, 0x10, 1}, {0x0010, 0x52, 0}, {0x0e94, 0x00, 0}, {0x0ea0, 0x00, 0}, {0x0e90, 0x0f, 0}, {0x0e98, 0x08, 0},
        {0x0e94, 0x07, 2}, {0x0e30, 0x00, 0}, {0x0e28, 0x04, 0}, {0x0e00, 0x80, 0}, {0x0e0c, 0xff, 0}, {0x0e38, 0x1f, 0},
        {0x0e2c, 0x01, 0}, {0x0e34, 0x0f, 0}, {0x0e1c, 0x0a, 0}, {0x0e14, 0x60, 0}, {0x0e3c, 0xb8, 0}, {0x0e04, 0x0c, 0},
        {0x0e20, 0x00, 0}, {0x0e08, 0x10, 1}, {0x0e10, 0x52, 0}, {0x0494, 0x00, 0}, {0x04a0, 0x00, 0}, {0x0490, 0x0f, 0},
        {0x0498, 0x08, 0}, {0x0494, 0x07, 2}, {0x0430, 0x00, 0}, {0x0400, 0x8e, 0}, {0x0438, 0xfe, 0}, {0x042c, 0x01, 0},
        {0x0434, 0x0f, 0}, {0x041c, 0x0a, 0}, {0x0414, 0x60, 0}, {0x043c, 0xb8, 0}, {0x0404, 0x0c, 0}, {0x0420, 0x00, 0},
        {0x0408, 0x10, 1}, {0x0410, 0x52, 0}, {0x0894, 0x00, 0}, {0x08a0, 0x00, 0}, {0x0890, 0x0f, 0}, {0x0898, 0x08, 0},
        {0x0894, 0x07, 2}, {0x0830, 0x00, 0}, {0x0800, 0x8e, 0}, {0x0838, 0xfe, 0}, {0x082c, 0x01, 0}, {0x0834, 0x0f, 0},
        {0x081c, 0x0a, 0}, {0x0814, 0x60, 0}, {0x083c, 0xb8, 0}, {0x0804, 0x0c, 0}, {0x0820, 0x00, 0}, {0x0808, 0x10, 1},
        {0x0810, 0x52, 0}, {0x0c94, 0x00, 0}, {0x0ca0, 0x00, 0}, {0x0c90, 0x0f, 0}, {0x0c98, 0x08, 0}, {0x0c94, 0x07, 2},
        {0x0c30, 0x00, 0}, {0x0c00, 0x8e, 0}, {0x0c38, 0xfe, 0}, {0x0c2c, 0x01, 0}, {0x0c34, 0x0f, 0}, {0x0c1c, 0x0a, 0},
        {0x0c14, 0x60, 0}, {0x0c3c, 0xb8, 0}, {0x0c04, 0x0c, 0}, {0x0c20, 0x00, 0}, {0x0c08, 0x10, 1}, {0x0c10, 0x52, 0},
    };

    static constexpr uint32_t control(unsigned n) { return 0x1000 + 4 * n; }
    static constexpr uint32_t status(unsigned n) { return 0x1000 + 0xb0 + 4 * n; }
    // How long the receiver waits before it trusts a lane, in ticks of its timer clock; from the link's frequency, as Linux does.
    static constexpr uint8_t settle(uint64_t linkHz, uint32_t timerHz) {
        const uint32_t bit = uint32_t(1000000000000ull / linkHz) / 2, tick = uint32_t(1000000000000ull / timerHz);
        return uint8_t((85000 + 6 * bit) / tick - 6);
    }

    // The clock lane and the first `lanes` data lanes, in the order of the board (data 0 and 1 on the first two places).
    void lanesOn(unsigned lanes, uint8_t settleCount) {
        uint32_t enable = 1u << 7;
        for (unsigned i = 0; i < lanes; ++i) enable |= 1u << (2 * i);
        io.write(control(5), enable);
        io.write(control(6), 1);
        io.write(control(7), 2);
        io.write(control(0), 0);
        for (const Lane &lane : kLanes) {
            io.write(lane.reg, lane.kind == 1 ? settleCount : lane.value);
            if (lane.kind == 2) io.delay(1);
        }
        for (unsigned i = 11; i < 22; ++i) io.write(control(i), 0);     // no interrupts
    }
    void lanesOff() {
        io.write(control(5), 0);
        io.write(control(6), 0);
    }

    void reset() {
        io.write(control(0), 1);
        io.sleep(5);
        io.write(control(0), 0);
    }
    // All ones: the receiver does not answer (no clock or no power).
    uint32_t version() {
        io.write(control(6), 2);        // show the revision in the status registers
        uint32_t v = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t byte = io.read(status(12 + i));
            if (byte == ~0u) return ~0u;
            v |= (byte & 0xff) << (8 * i);
        }
        io.write(control(6), 0);
        return v;
    }
};

}  // namespace a14
