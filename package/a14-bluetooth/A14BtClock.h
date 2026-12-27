// SPDX-License-Identifier: BSD-2-Clause-Patent
// The clock of the Bluetooth chip's UART (serial engine 6 of QUP 1), after Linux gcc-x1e80100.c. Gcc supplies read(reg), write(reg, value)
// and delay(us). The four clocks of the QUP itself also feed the keyboard's engine, so they are only ever switched on.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Gcc> struct BtClock {
    enum : uint32_t { PllMode = 0x0, PllVote = 0x52030, Vote = 0x52008, Branch = 0x18764, Rcg = 0x18770, Off = 1u << 31 };
    // Core 2x, core, and both AHB clocks of the QUP; the engine.
    static constexpr uint32_t kWrapperVotes = 0xfu << 18, kEngineVote = 1u << 28, kHz = 48000000;
    static constexpr uint32_t kWrapper[4] = {0x23150, 0x23154, 0x23158, 0x23168};
    Gcc &gcc;

    bool wait(uint32_t reg, uint32_t mask, uint32_t value) const {
        for (unsigned i = 0; i < 1000; ++i) {
            if ((gcc.read(reg) & mask) == value) return true;
            gcc.delay(10);
        }
        return false;
    }
    // 48 MHz: PLL 0's even output (300 MHz) * 4 / 25. That is 16 * 3 Mbaud exactly, and 115200 baud but for 0.16 %.
    // Answers 0, or the number of the step that failed.
    int on() const {
        gcc.write(PllVote, gcc.read(PllVote) | 1);
        if (!wait(PllMode, 1u << 31, 1u << 31)) return 1;
        gcc.write(Vote, gcc.read(Vote) | kWrapperVotes);
        for (uint32_t reg : kWrapper) {
            // Bit 1: gated by the hardware while idle, which is as good as on.
            unsigned i = 0;
            for (; i < 1000; ++i) {
                const uint32_t v = gcc.read(reg);
                if (!(v & Off) || (v & 2)) break;
                gcc.delay(10);
            }
            if (i == 1000) return 2;
        }
        const uint32_t config = 2u << 12 | 6u << 8 | 1u, m = 4, n = 25;
        if (gcc.read(Rcg + 4) != config || gcc.read(Rcg + 8) != m || gcc.read(Rcg + 0xc) != (~(n - m) & 0xffff)) {
            gcc.write(Rcg + 8, m);
            gcc.write(Rcg + 0xc, ~(n - m) & 0xffff);
            gcc.write(Rcg + 0x10, ~n & 0xffff);
            gcc.write(Rcg + 4, config);
            gcc.write(Rcg, gcc.read(Rcg) | 1);
        }
        if (!wait(Rcg, 1, 0)) return 3;
        gcc.write(Vote, gcc.read(Vote) | kEngineVote);
        return wait(Branch, Off, 0) ? 0 : 4;
    }
};

}  // namespace a14
