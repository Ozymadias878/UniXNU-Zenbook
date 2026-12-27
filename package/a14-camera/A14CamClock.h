// SPDX-License-Identifier: GPL-2.0-only
// The clocks and the power domain that the camera's control bus and the sensor need, after Linux camcc-x1e80100.c, gcc-x1e80100.c, gdsc.c and
// clk-rcg2.c. Everything here runs from the crystal (19.2 MHz): none of the camera clock controller's PLLs is started, and PLL 8 does not
// lock on this chip at all (Linux purwa.dtsi). That is enough for the bus and for the sensor's own clock, not for pictures.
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
        uint32_t domain = cc.read(TitanTop);
        if (domain == ~0u) return 1;            // the controller does not answer
        // By registers alone, with Linux's waits between the states.
        domain = (domain & ~(0xfffu << 12 | 6u)) | 2u << 20 | 2u << 16 | 0xfu << 12;
        cc.write(TitanTop, domain);
        cc.write(TitanTop, domain & ~1u);
        if (!wait(cc, TitanTop + 4, 1u << 16, 1u << 16)) return 2;
        cc.delay(1);
        cc.write(TitanTop, cc.read(TitanTop) | 1u << 11);   // keep the registers' contents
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
        const uint32_t domain = cc.read(TitanTop);
        if (domain == ~0u) return;
        cc.write(TitanTop, domain | 1);
        (void)wait(cc, TitanTop + 4, 1u << 15, 1u << 15);
    }
    // The sensor's own clock, 19.2 MHz on its pin.
    bool sensorClock(bool on) const {
        if (!on) return branch(Mclk4, false);
        return crystal(Mclk4Source) && branch(Mclk4, true);
    }
};

}  // namespace a14
