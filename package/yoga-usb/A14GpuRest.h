// SPDX-License-Identifier: BSD-2-Clause-Patent
// Switches the GPU off for a sleep, as a6xx_gmu_shutdown in Linux does: its bus is stopped, its management processor (GMU) takes the core's
// power, clock and memory votes away, and is then held. The power domain around the GMU (CX) and the translation tables stay as they are.
// It comes back by the start sequence of YogaGpuBringup.h. No kernel dependencies: tests/a14-gpu-rest.cpp runs it against a model.
#pragma once
#include <stdint.h>

namespace a14 {
// Gpu: read(register), write(register, value) by 32-bit words, delay(us), idle() (nothing is drawn or waits), halt() (its bus answers no more),
// slumber() (the GMU's message for that; 0 is done).
template<class Gpu>
struct GpuRest {
    static constexpr uint32_t kCounter = 0x1f840, kToGmu = 0x1f994, kPower = 0x1f8d0, kFence = 0x23b10, kBusy = 0x23b0c, kHold = 0x1f800;
    static constexpr uint32_t kRelease = 1u << 31, kOffBits = 3, kBusyBit = 1u << 30;
    static constexpr uint32_t kOuterHalt = 0x16, kBusHalt = 0x3c45;
    enum Result : uint8_t { Nothing, Off, Busy, NoHalt, NoSlumber, StillOn };
    Gpu &gpu;

    Result off() {
        if ((gpu.read(kPower) & kOffBits) || !gpu.idle()) return Busy;
        if (!gpu.halt()) {
            gpu.write(kBusHalt, 0);
            gpu.write(kOuterHalt, 0);
            return NoHalt;
        }
        gpu.write(kCounter, 0);                 // it counts as work for the GMU
        gpu.write(kToGmu, kRelease);            // the request that kept the core on since the start
        gpu.delay(1000);
        const int said = gpu.slumber();
        gpu.write(kFence, 0);
        bool dark = false;
        for (unsigned i = 0; !said && !dark && i < 200; ++i) {
            dark = (gpu.read(kPower) & kOffBits) == kOffBits && !(gpu.read(kBusy) & kBusyBit);
            if (!dark) gpu.delay(100);
        }
        gpu.write(kHold, 1);                    // from here on only the start sequence brings it back
        return said ? NoSlumber : dark ? Off : StillOn;
    }
};
}
