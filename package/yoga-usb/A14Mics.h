// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14Speakers.h"

// The two built-in microphones. They are digital, share one clock and one data pin, and hang on the voice part of the codec, which turns
// their bits into samples. The same clocks and power as for the speakers have to be on,
// and their supply comes from the headphone chip (Headphones::supply). The numbers are from Linux's lpass-va-macro.c,
// hamoa.dtsi (dmic01_default) and x1-asus-zenbook-a14.dtsi, and from alsa-ucm-conf (DMIC0EnableSeq.conf, DMIC1EnableSeq.conf).
//
// Io: as in A14Speakers.h.
namespace a14 {

template<class Io>
class Mics {
    static constexpr uint32_t kGain = 16;  // dB, as in alsa-ucm-conf
    Io &io;

    // One of the two paths, a register from 0x400 on.
    void path(uint32_t which, uint32_t reg, uint32_t mask, uint32_t bits) { change(io, kVoice, reg + 0x80 * which, mask, bits); }
    void both(uint32_t reg, uint32_t mask, uint32_t bits) { for (uint32_t i = 0; i < 2; ++i) path(i, reg, mask, bits); }
public:
    explicit Mics(Io &i) : io(i) {}

    void start() {
        wakeVoice(io);
        io.write(kPins, 0x6004, 2);
        pin(io, 6, 1, 0, 3, true);   // their clock
        pin(io, 7, 1, 0, 3, false);  // and data
        change(io, kVoice, 0x94, 0x80, 0);
        change(io, kVoice, 0x84, 0x0e, 0);  // 9.6 MHz / 2
        change(io, kVoice, 0x84, 0x01, 1);
        for (uint32_t i = 0; i < 2; ++i) {
            change(io, kVoice, 0x100 + 8 * i, 0xf0, (i + 1) << 4);  // microphone 0 to the first path, 1 to the second
            change(io, kVoice, 0x104 + 8 * i, 0x01, 0);
        }
        both(0x400, 0x1f, 0x14);  // 48 kHz, muted
        both(0x404, 0x86, 0x80);  // digital
        both(0x400, 0x20, 0x20);  // their clock
        both(0x418, 0x01, 0);
        io.sleepUs(1000);
        both(0x404, 0x60, 0x40);  // nothing below 150 Hz
        both(0x418, 0x02, 0x02);
        io.sleepUs(1000);
        both(0x418, 0x02, 0);
        io.sleepUs(1000);
        both(0x418, 0x01, 0x01);
        io.sleepUs(6000);
        both(0x40c, 0xff, kGain);
        both(0x400, 0x10, 0);
    }
    // How often their data pin is high in 64 looks: 0 and 64 mean that nothing comes from them.
    uint32_t high() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < 64; ++i) n += io.read(kPins, 0x7004) & 1;
        return n;
    }
    void stop() {
        both(0x400, 0x10, 0x10);
        both(0x400, 0x20, 0);
        change(io, kVoice, 0x84, 0x01, 0);
    }
};

}  // namespace a14
