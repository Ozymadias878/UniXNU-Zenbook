// SPDX-License-Identifier: GPL-2.0-only
// The video decoder's clocks and power domains, after Linux videocc-x1p42100.c, gcc-x1e80100.c, gdsc.c, clk-rcg2.c, clk-alpha-pll.c and
// the order of iris_vpu_power_on_controller and iris_vpu_power_on_hw. One operating point, the lowest of Linux's purwa.dtsi: PLL 0 at
// 420 MHz, the decoder's core at 210 MHz and its bitstream engine at 105 MHz. The voltages are not asked for here.
// Nothing here writes a register of the decoder itself (0xaa00000 to 0xaaeffff): only the main clock controller (Gcc, 0x100000) and the
// video clock controller (Cc, 0xaaf0000).
// Gcc and Cc supply read(reg), write(reg, value) and delay(us). A register that does not answer reads as all ones.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Gcc, class Cc> struct VideoPower {
    enum : uint32_t {
        GccAhb = 0x32004, GccXo = 0x32030, GccAxi = 0x32018,    // the last one's bit 2 holds the decoder's memory side in reset
        Pll0 = 0x0, PllLocked = 1u << 31,
        CoreSource = 0x8000, EngineSource = 0x8154,
        Control = 0x8064, Core = 0x80b8, Engine = 0x8170,       // clock branches: the controller's processor, the core, the bitstream engine
        ControlDomain = 0x804c, CoreDomain = 0x80a4,            // the second register of each is 4 further
        Off = 1u << 31,
    };
    static constexpr uint32_t kAlways[] = {0x80f4, 0x8150, 0x8124};     // bus, sleep and crystal clocks of the controller itself
    Gcc &gcc;
    Cc &cc;

    template <class W> static bool wait(W &w, uint32_t reg, uint32_t mask, uint32_t value, unsigned us = 2000) {
        for (unsigned i = 0; i <= us; i += 10) {
            const uint32_t v = w.read(reg);
            if (v != ~0u && (v & mask) == value) return true;
            w.delay(10);
        }
        return false;
    }
    // Linux clk_lucid_ole_pll_configure and alpha_pll_lucid_evo_enable, with video_cc_pll0_config. A PLL that runs already is left.
    bool pll() const {
        const uint32_t at = Pll0, mode = cc.read(at);
        if (mode == ~0u) return false;
        if ((mode & 1) && (cc.read(at + 4) & 1)) return true;
        cc.write(at + 0x10, 0x15 | 0x44u << 16 | 0x44u << 24);      // 21.875 times 19.2 MHz, with both calibration values
        cc.write(at + 0x14, 0xe000);
        cc.write(at + 0x20, 0x20485699);
        cc.write(at + 0x24, 0x00182261);
        cc.write(at + 0x28, 0x82aa299c);
        cc.write(at + 0x18, 0);
        cc.write(at + 0x1c, 0x00000005);
        cc.write(at + 0x2c, 0);
        cc.write(at + 0x30, 0x00000003);
        cc.write(at + 0x34, 0x00009000);
        cc.write(at + 0x38, 0x00000034);
        cc.write(at, cc.read(at) & ~1u);            // no output
        cc.write(at + 4, 0);                        // standby
        cc.write(at, cc.read(at) | 4);              // out of reset
        cc.write(at + 4, 1);                        // run
        if (!wait(cc, at, PllLocked, PllLocked, 5000)) return false;
        cc.write(at + 0x18, cc.read(at + 0x18) | 7);
        cc.write(at, cc.read(at) | 1);
        return true;
    }
    void pllOff() const {
        const uint32_t mode = cc.read(Pll0);
        if (mode == ~0u) return;
        cc.write(Pll0, mode & ~1u);
        cc.write(Pll0 + 0x18, cc.read(Pll0 + 0x18) & ~7u);
        cc.write(Pll0 + 4, 0);
    }
    // A clock source: select 0 the crystal, 1 the PLL; divider is twice the division, less one. Bit 20 lets the hardware gate it, as
    // Linux sets for these two.
    bool source(uint32_t rcg, uint32_t select, uint32_t divider) const {
        const uint32_t config = cc.read(rcg + 4);
        if (config == ~0u) return false;
        const uint32_t wanted = (config & ~0x371fu) | 1u << 20 | select << 8 | divider;
        if (config != wanted) {
            cc.write(rcg + 4, wanted);
            cc.write(rcg, cc.read(rcg) | 1);
        }
        return wait(cc, rcg, 1, 0);
    }
    // A power domain, by registers alone, with Linux's waits between the states (2, 2 and 6). Its second register says when it is up or
    // down.
    bool domain(uint32_t reg, bool on) const {
        uint32_t v = cc.read(reg);
        if (v == ~0u) return false;
        if (!on) {
            cc.write(reg, v | 1);
            return wait(cc, reg + 4, 1u << 15, 1u << 15);
        }
        v = (v & ~(0xfffu << 12 | 6u)) | 2u << 20 | 2u << 16 | 6u << 12;
        cc.write(reg, v);
        cc.write(reg, v & ~1u);
        if (!wait(cc, reg + 4, 1u << 16, 1u << 16)) return false;
        cc.delay(1);
        cc.write(reg, cc.read(reg) | 1u << 11);     // keep the registers' contents
        return true;
    }
    bool branch(uint32_t reg, bool on) const {
        const uint32_t v = cc.read(reg);
        if (v == ~0u) return false;
        cc.write(reg, on ? v | 1 : v & ~1u);
        return on ? wait(cc, reg, Off, 0) : true;
    }
    // Answers 0, or the number of the step that failed; after a failure, call off(). From step 7 on the controller's side is up and only
    // the decoding core's is not.
    int on() const {
        gcc.write(GccAhb, gcc.read(GccAhb) | 1);
        gcc.write(GccXo, gcc.read(GccXo) | 1);
        gcc.delay(100);
        if (cc.read(ControlDomain) == ~0u) return 1;    // the controller does not answer
        for (uint32_t reg : kAlways) cc.write(reg, cc.read(reg) | 1);
        if (!pll()) return 2;
        if (!source(CoreSource, 1, 3)) return 3;        // 210 MHz
        if (!source(EngineSource, 1, 1)) return 4;      // 420 MHz, of which the engine gets a quarter
        if (!domain(ControlDomain, true)) return 5;
        gcc.write(GccAxi, gcc.read(GccAxi) | 4);        // Linux: the reset of the memory side, for a millisecond
        gcc.delay(1000);
        gcc.write(GccAxi, gcc.read(GccAxi) & ~4u);
        gcc.delay(1000);
        gcc.write(GccAxi, gcc.read(GccAxi) | 1);        // Linux does not wait for this one
        if (!branch(Control, true)) return 6;
        if (!domain(CoreDomain, true)) return 7;
        if (!branch(Core, true)) return 8;
        if (!branch(Engine, true)) return 9;
        return 0;
    }
    // Always goes through every step, so that a half-finished on() ends here as well. Answers which domains say they are down: bit 0
    // the core's, bit 1 the controller's.
    unsigned off() const {
        unsigned down = 0;
        (void)branch(Engine, false);
        (void)branch(Core, false);
        down |= domain(CoreDomain, false) ? 1 : 0;
        (void)branch(Control, false);
        gcc.write(GccAxi, gcc.read(GccAxi) & ~1u);
        down |= domain(ControlDomain, false) ? 2 : 0;
        (void)source(EngineSource, 0, 0);               // so that the PLL can stop
        (void)source(CoreSource, 0, 0);
        pllOff();
        gcc.write(GccXo, gcc.read(GccXo) & ~1u);
        gcc.write(GccAhb, gcc.read(GccAhb) & ~1u);
        return down;
    }
};

}  // namespace a14
