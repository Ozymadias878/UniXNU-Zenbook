// SPDX-License-Identifier: GPL-2.0-only
// The receiver of the camera's lanes (CSIPHY 4, a 4 nm two-phase D-PHY), after Linux phy-qcom-mipi-csi2-3ph-dphy.c. For now: its reset and
// its version. Io supplies read(reg), write(reg, value) and sleep(ms). The common registers start at 0x1000.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Io> struct CamPhy {
    Io &io;
    static constexpr uint32_t control(unsigned n) { return 0x1000 + 4 * n; }
    static constexpr uint32_t status(unsigned n) { return 0x1000 + 0xb0 + 4 * n; }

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
