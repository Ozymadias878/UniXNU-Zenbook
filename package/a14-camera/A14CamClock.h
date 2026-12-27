// SPDX-License-Identifier: GPL-2.0-only
// The clocks and the power domain that the camera's control bus and the sensor need, after Linux camcc-x1e80100.c, gcc-x1e80100.c, gdsc.c and
// clk-rcg2.c. Everything here runs from the crystal (19.2 MHz): none of the camera clock controller's PLLs is started, and PLL 8 does not
// lock on this chip at all (Linux purwa.dtsi). That is enough for the bus and for the sensor's own clock. The picture path further down
// needs PLL 0 and PLL 3.
// Gcc and Cc supply read(reg), write(reg, value) and delay(us). A register that does not answer reads as all ones.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Gcc, class Cc> struct CamClock {
    enum : uint32_t {
        GccCameraAhb = 0x26004, GccCameraXo = 0x26028,
        TitanTop = 0x13a6c,                     // the power domain; its second register is 4 further
        SlowAhbSource = 0x10148, AxiSource = 0x138f8, Cci1Source = 0x1378c, Mclk4Source = 0x15070,
        CpasAhb = 0x138bc, Axi = 0x13910, Cci1 = 0x138b8, Mclk4 = 0x15088,
        Off = 1u << 31,
    };
    static constexpr uint32_t kHz = 19200000;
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
    // A source: the crystal, undivided, without the fraction counter.
    bool crystal(uint32_t rcg) const {
        const uint32_t config = cc.read(rcg + 4);
        if (config == ~0u) return false;
        if (config & 0x371f) {      // divider 4:0, source 10:8, counter mode 13:12
            cc.write(rcg + 4, config & ~0x371fu);
            cc.write(rcg, cc.read(rcg) | 1);
        }
        return wait(cc, rcg, 1, 0);
    }
    // A power domain: by registers alone, with Linux's waits between the states. Its second register says when it is up or down.
    bool domain(uint32_t reg, bool on) const {
        uint32_t v = cc.read(reg);
        if (v == ~0u) return false;
        if (!on) {
            cc.write(reg, v | 1);
            return wait(cc, reg + 4, 1u << 15, 1u << 15);
        }
        v = (v & ~(0xfffu << 12 | 6u)) | 2u << 20 | 2u << 16 | 0xfu << 12;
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
    // The bus's side. Answers 0, or the number of the step that failed; after a failure, call off().
    int on() const {
        gcc.write(GccCameraAhb, gcc.read(GccCameraAhb) | 1);
        gcc.write(GccCameraXo, gcc.read(GccCameraXo) | 1);
        gcc.delay(100);
        if (cc.read(TitanTop) == ~0u) return 1;     // the controller does not answer
        if (!domain(TitanTop, true)) return 2;
        if (!crystal(SlowAhbSource)) return 3;
        if (!crystal(AxiSource)) return 4;
        if (!crystal(Cci1Source)) return 5;
        if (!branch(Axi, true)) return 6;
        if (!branch(CpasAhb, true)) return 7;
        if (!branch(Cci1, true)) return 8;
        return 0;
    }
    void off() const {
        (void)sensorClock(false);
        (void)branch(Cci1, false);
        (void)branch(CpasAhb, false);
        (void)branch(Axi, false);
        (void)domain(TitanTop, false);
    }
    // ---- The picture path: the lanes' receiver (CSIPHY 4), the decoder (CSID) and the part that writes pictures to memory (IFE 0) ----
    // These need two PLLs: PLL 0 at 1200 MHz (main; even 600, odd 400) and PLL 3 at 691.2 MHz (even 345.6). The rates are those Linux's
    // camss and its CSI-2 PHY driver ask for on this chip with a 400 MHz link. on() comes first, and pictureOff() before off().
    enum : uint32_t {
        Pll0 = 0x0, Pll3 = 0x3000, PllLocked = 1u << 31,
        GccHfAxi = 0x26010, GccSfAxi = 0x2601c,
        FastAhbSource = 0x10018, CphyRxSource = 0x11164, Csi4TimerSource = 0x1538c, CsidSource = 0x138d4, Ife0Source = 0x11018,
        AxiNrt = 0x13920, CoreAhb = 0x13a80, CpasFastAhb = 0x138c8, CpasIfe0 = 0x11150, Csid = 0x138ec, CsidCsiphyRx = 0x15100,
        Csiphy4 = 0x154bc, Csi4Timer = 0x154b8, Ife0 = 0x11144, Ife0FastAhb = 0x11160,
        Ife0Domain = 0x11004,
    };
    static constexpr uint32_t kTimerHz = 266666667;     // of the receiver's timer, for its settle count
    struct Source { uint32_t rcg, select, divider; };   // divider: twice the division, less one
    static constexpr Source kSources[] = {
        {AxiSource, 3, 0},          // 400 MHz
        {FastAhbSource, 2, 14},     // 80 MHz
        {CphyRxSource, 1, 7},       // 300 MHz
        {Csi4TimerSource, 3, 2},    // 266.67 MHz
        {CsidSource, 1, 7},         // 300 MHz
        {Ife0Source, 6, 0},         // 345.6 MHz, from PLL 3
    };
    static constexpr uint32_t kBranches[] = {AxiNrt, CoreAhb, CpasFastAhb, CpasIfe0, Csid, CsidCsiphyRx, Csiphy4, Csi4Timer, Ife0, Ife0FastAhb};

    // Linux clk_lucid_ole_pll_configure and alpha_pll_lucid_evo_enable. A PLL that runs already is left as it is.
    bool pll(uint32_t at, uint32_t l, uint32_t alpha, uint32_t user) const {
        const uint32_t mode = cc.read(at);
        if (mode == ~0u) return false;
        if (!((mode & 1) && (cc.read(at + 4) & 1))) {
            cc.write(at + 0x10, l | 0x44u << 16 | 0x44u << 24);     // with both calibration values
            if (alpha) cc.write(at + 0x14, alpha);
            cc.write(at + 0x20, 0x20485699);
            cc.write(at + 0x24, 0x00182261);
            cc.write(at + 0x28, 0x82aa299c);
            cc.write(at + 0x18, user);
            cc.write(at + 0x1c, 0x00000005);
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
        }
        return true;
    }
    void pllOff(uint32_t at) const {
        const uint32_t mode = cc.read(at);
        if (mode == ~0u) return;
        cc.write(at, mode & ~1u);
        cc.write(at + 0x18, cc.read(at + 0x18) & ~7u);
        cc.write(at + 4, 0);
    }
    bool source(const Source &s) const {
        const uint32_t config = cc.read(s.rcg + 4);
        if (config == ~0u) return false;
        const uint32_t wanted = (config & ~0x371fu) | s.select << 8 | s.divider;
        if (config != wanted) {
            cc.write(s.rcg + 4, wanted);
            cc.write(s.rcg, cc.read(s.rcg) | 1);
        }
        return wait(cc, s.rcg, 1, 0);
    }
    // Answers 0, or the number of the step that failed; after a failure, call pictureOff().
    int pictureOn() const {
        if (!pll(Pll0, 0x3e, 0x8000, 0x00008400)) return 20;
        if (!pll(Pll3, 0x24, 0, 0x00000400)) return 21;
        gcc.write(GccHfAxi, gcc.read(GccHfAxi) | 1);
        gcc.write(GccSfAxi, gcc.read(GccSfAxi) | 1);
        int step = 30;
        for (const Source &s : kSources) { if (!source(s)) return step; ++step; }
        if (!domain(Ife0Domain, true)) return 40;
        step = 50;
        for (uint32_t reg : kBranches) { if (!branch(reg, true)) return step; ++step; }
        return 0;
    }
    void pictureOff() const {
        for (unsigned i = sizeof kBranches / sizeof kBranches[0]; i--;) (void)branch(kBranches[i], false);
        (void)domain(Ife0Domain, false);
        for (const Source &s : kSources) (void)crystal(s.rcg);      // so that the PLLs can stop
        gcc.write(GccSfAxi, gcc.read(GccSfAxi) & ~1u);
        gcc.write(GccHfAxi, gcc.read(GccHfAxi) & ~1u);
        pllOff(Pll3);
        pllOff(Pll0);
    }

    // The sensor's own clock, 19.2 MHz on its pin.
    bool sensorClock(bool on) const {
        if (!on) return branch(Mclk4, false);
        return crystal(Mclk4Source) && branch(Mclk4, true);
    }
};

}  // namespace a14
