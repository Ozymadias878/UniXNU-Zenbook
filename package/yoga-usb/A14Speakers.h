// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14SoundWire.h"

// The way to the two speaker amplifiers (WSA8845), once the audio processor has turned on the clocks and the power of these registers
// (A14SoundLink.h). Without them the first read hangs the machine. The numbers are from Linux: hamoa.dtsi, x1-asus-zenbook-a14.dtsi,
// lpass-va-macro.c, lpass-wsa-macro.c, lpasscc-sc8280xp.c, pinctrl-lpass-lpi.c, pinctrl-sm8550-lpass-lpi.c, soundwire/qcom.c and
// soundwire/stream.c, wsa884x.c, and alsa-ucm-conf for what its users switch on.
//
// Io: read(block, reg), write(block, reg, value), sleepUs(us).
namespace a14 {

struct SpeakerSetting { uint16_t reg; uint8_t value; };
// What Linux writes to a fresh amplifier (wsa884x_reg_init), and then for a speaker without battery protection data.
constexpr SpeakerSetting kSpeakerSettings[] = {
    {0x3004, 0x66}, {0x300b, 0xd1}, {0x3090, 0x6a}, {0x3091, 0x24}, {0x30a0, 0xf8}, {0x30aa, 0xe3}, {0x30ba, 0x13}, {0x3432, 0xe6},
    {0x3458, 0x79}, {0x3459, 0x05}, {0x3461, 0x11}, {0x3473, 0x0a}, {0x3474, 0x08}, {0x3475, 0xf3}, {0x3476, 0x07}, {0x3477, 0x79},
    {0x3479, 0x0b}, {0x347b, 0x8a}, {0x347c, 0x9b}, {0x347d, 0x68}, {0x347f, 0xf0}, {0x3480, 0x20}, {0x3481, 0x83}, {0x3482, 0x7f},
    {0x3483, 0x9d}, {0x3484, 0x82}, {0x3485, 0x8b}, {0x3486, 0x9b}, {0x3487, 0x3f}, {0x34b0, 0x70}, {0x34d0, 0x67}, {0x34e1, 0x5b},
    {0x34e2, 0x62}, {0x34e3, 0x6a}, {0x34e4, 0x72}, {0x34e5, 0x79}, {0x34e6, 0x7e}, {0x34e7, 0x84}, {0x34e8, 0x8b}, {0x34e9, 0x90},
    {0x34ea, 0x9d}, {0x34eb, 0xaa}, {0x34ec, 0xb7}, {0x34ed, 0xc1}, {0x34ee, 0xd0}, {0x34ef, 0xec}, {0x3505, 0x00}, {0x38a6, 0x00},
    {0x38a8, 0x20},
    {0x3021, 0x27}, {0x3020, 0x87}, {0x34b9, 0x0e}, {0x34b0, 0xf0}, {0x3091, 0xd4},
};
// The amplifiers' own gain, at the limit that Linux keeps until something watches how hot the speakers get (x1e80100_snd_init).
constexpr uint8_t kSpeakerGain = 25 << 1;

// The three streams of an amplifier: samples, gain, boost. The bus' port, the channels in it, and where they are in a frame.
struct SpeakerPort { uint8_t port, channels, interval, first, second, packed; };
constexpr SpeakerPort kSpeakerPorts[2][3] = {
    {{1, 0x1, 0x07, 0x01, 0xff, 0}, {2, 0xf, 0x1f, 0x03, 0x07, 1}, {3, 0x3, 0x3f, 0x05, 0x1f, 1}},
    {{4, 0x1, 0x07, 0x02, 0xff, 0}, {5, 0xf, 0x1f, 0x04, 0x07, 1}, {6, 0x3, 0x3f, 0x15, 0x1f, 1}},
};

// The speaker part's path of one side. Those of the right side are 0x80 further, from 0x500 on 0x40.
struct PathSetting { uint16_t reg; uint8_t mask, bits; };
constexpr PathSetting kPathSettings[] = {
    {0x408, 0x08, 0x08}, {0x504, 0x7c, 0x44},  // samples for the amplifiers at 2.4 MHz, their boost
    {0x400, 0x0f, 0x04},                       // 48 kHz
    {0x400, 0x20, 0x20}, {0x410, 0x03, 0x03}, {0x400, 0x10, 0x10},  // its clock, no constant voltage, muted
    {0x430, 0x3f, 0x11}, {0x404, 0x04, 0x04},  // less second harmonic
    {0x44c, 0x01, 0x01}, {0x408, 0x01, 0x01}, {0x500, 0x10, 0x10}, {0x418, 0x10, 0x00},
};
constexpr int kLoudest = -3;  // dB, as Linux has it for the same reason as above

template<class Io>
class Speakers {
    Io &io;
    uint32_t side[2] = {};    // the places on the bus of the left and the right one

    void change(SoundBlock block, uint32_t reg, uint32_t mask, uint32_t bits) {
        a14::change(io, block, reg, mask, bits);
    }
    void path(uint32_t right, uint32_t reg, uint32_t mask, uint32_t bits) {
        change(kSpeaker, reg + right * (reg < 0x500 ? 0x80 : 0x40), mask, bits);
    }
    // The bus has two sets of settings and changes from one to the other between two frames, in all devices at once.
    bool streams(uint32_t set, bool run) {
        for (uint32_t i = 0; i < 2; ++i) for (uint32_t n = 0; n < 3; ++n) {
            const SpeakerPort &p = kSpeakerPorts[i][n];
            const uint32_t there = 0x100 * (n + 1), here = 0x100u * (p.port - 1u) + 0x40 * set;
            put(side[i], there + 0x02, 0);
            put(side[i], there + 0x22 + 0x10 * set, p.interval);
            put(side[i], there + 0x24 + 0x10 * set, p.first);
            put(side[i], there + 0x20 + 0x10 * set, run ? p.channels : 0);
            io.write(kWire, 0x1134 + here, 0xf0);
            io.write(kWire, 0x1138 + here, p.packed);
            io.write(kWire, 0x1124 + here, p.interval | uint32_t(p.first) << 8 | uint32_t(p.second) << 16 | (run ? uint32_t(p.channels) << 24 : 0));
        }
        return wire.change(set);
    }
    void put(uint32_t device, uint32_t reg, uint32_t value) { wire.put(device, reg, value); }
public:
    SoundWire<Io> wire;

    explicit Speakers(Io &i) : io(i), wire(i, kWire, kResets, 0xb0) {}

    // The clocks inside the two codec parts, the pins, and the bus controller. Returns whether the bus runs.
    bool open() {
        wakeVoice(io);
        change(kVoice, 0x08, 1, 1);
        // The speaker part: its bus out of reset, 9.6 MHz, its clocks.
        change(kSpeaker, 0x08, 2, 2);
        change(kSpeaker, 0x08, 1, 1);
        change(kSpeaker, 0x08, 2, 0);
        change(kSpeaker, 0x88, 1, 1);
        change(kSpeaker, 0x00, 1, 1);
        change(kSpeaker, 0x04, 1, 1);

        change(kSlew, 0xa000, 0xfu << 16, 5u << 16);
        pin(io, 10, 2, 0, 0, false);  // the bus' clock
        pin(io, 11, 2, 2, 0, false);  // and data
        off();
        return wire.start();
    }

    // Both amplifiers have one reset pin, which is on while it is low.
    void off() { io.write(kPins, 0xc004, 0); pin(io, 12, 0, 0, 7, true); }
    void on() { io.write(kPins, 0xc004, 2); pin(io, 12, 0, 0, 7, true); }

    // Takes both amplifiers out of reset and waits for them. False when one is missing or is something else.
    bool wake() {
        on();
        (void)wire.until(100, 2000, [&] { return (wire.present() & 0x3c) == 0x14; });
        side[0] = side[1] = 0;
        for (uint32_t device = 1; device <= 2; ++device) {
            const uint64_t id = wire.present() >> 2 * device & 3 ? wire.identity(device) : 0;
            if ((id & 0xf0ffffffffff) == 0x200217020400 && (id >> 40 & 15) < 2) side[id >> 40 & 15] = device;
        }
        return side[0] && side[1];
    }

    // Gets both amplifiers to answer. Between two runs they stay out of reset, so mostly they just do.
    bool ready() {
        for (uint32_t tries = 0; tries < 4; ++tries) {
            if (tries && !(open() && wake())) continue;
            if (side[0] && side[1] && wire.get(side[0], 0x3880) >= 0 && wire.get(side[1], 0x3880) >= 0) return true;
        }
        return false;
    }

    // Sound can come out from here on. decibels: of the digital path, 0 is full scale.
    bool play(int decibels) {
        for (const uint32_t device : side) {
            for (const SpeakerSetting &s : kSpeakerSettings) put(device, s.reg, s.value);
            const int kind = wire.get(device, 0x3880);
            put(device, 0x3504, kind >= 0 && (kind & 15) == 12 ? 0x2d : 0x1d);  // WSA8845H or not
            put(device, 0x34b1, kSpeakerGain);
        }
        change(kSpeaker, 0x100, 7, 1);  // the first channel to the left path
        change(kSpeaker, 0x108, 7, 2);
        const bool runs = streams(1, true);
        for (uint32_t i = 0; i < 2; ++i) {
            for (const PathSetting &p : kPathSettings) path(i, p.reg, p.mask, p.bits);
            volume(decibels);
            path(i, 0x400, 0x10, 0);
        }
        if (runs) for (const uint32_t device : side) {
            put(device, 0x348b, 1);  // quiet when the samples stop coming
            put(device, 0x34b1, kSpeakerGain | 1);
            put(device, 0x3430, 1);
        }
        return runs;
    }
    void volume(int decibels) {
        const uint32_t v = uint32_t(decibels < -84 ? -84 : decibels < kLoudest ? decibels : kLoudest) & 0xff;
        io.write(kSpeaker, 0x414, v);
        io.write(kSpeaker, 0x494, v);
    }

    // Silent, but still there: off() is for good.
    void stop() {
        for (const uint32_t device : side) {
            put(device, 0x34b1, kSpeakerGain);
            put(device, 0x3430, 0);
            put(device, 0x348b, 0);
        }
        io.sleepUs(5000);
        (void)streams(0, false);
        for (uint32_t i = 0; i < 2; ++i) {
            path(i, 0x400, 0x10, 0x10);
            path(i, 0x500, 0x10, 0);
            path(i, 0x44c, 0x01, 0);
            path(i, 0x400, 0x20, 0);
        }
    }
    // How the amplifiers are: 0 left, 1 right; the state of their power stage, its errors, and their interrupts.
    void how(uint32_t which, int (&out)[5]) {
        constexpr uint16_t regs[5] = {0x3435, 0x3436, 0x3438, 0x3439, 0x3583};
        for (uint32_t i = 0; i < 5; ++i) out[i] = wire.get(side[which], regs[i]);
    }
    uint32_t place(uint32_t which) const { return side[which]; }
};

}  // namespace a14
