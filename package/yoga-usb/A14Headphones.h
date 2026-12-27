// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14SoundWire.h"

// The headphone chip (WCD9385), which the jack hangs on. It sits on two SoundWire buses of its own: over the one it receives the sound,
// over the other it sends what a headset's microphone hears. All its registers but the ports' are on the sending side. The numbers are from Linux:
// wcd938x.c, wcd-mbhc-v2.c, lpass-tx-macro.c, lpass-rx-macro.c, hamoa.dtsi and x1-asus-zenbook-a14.dtsi.
//
// Io: as in A14SoundWire.h.
namespace a14 {

struct ChipSetting { uint16_t reg; uint8_t mask, bits, ms; };  // and how long to wait after it
// A fresh chip: wcd938x_io_init, then the interrupts and voltages for the microphones as wcd938x_soc_codec_probe has them.
constexpr ChipSetting kChipSettings[] = {
    {0x3103, 0x0e, 0x0e, 0}, {0x3103, 0x80, 0x80, 1}, {0x3103, 0x40, 0x40, 1}, {0x312a, 0x10, 0x00, 0}, {0x3029, 0xf0, 0x80, 0},
    {0x3001, 0x80, 0x80, 0}, {0x3001, 0x40, 0x40, 10}, {0x3001, 0x40, 0x00, 0}, {0x3132, 0xf0, 0x00, 0}, {0x3140, 0x1f, 0x15, 0},
    {0x3141, 0x1f, 0x15, 0}, {0x30dd, 0xc0, 0x80, 0}, {0x345b, 0x02, 0x02, 0}, {0x31e1, 0xff, 0x14, 0}, {0x31df, 0x1f, 0x08, 0},
    {0x34d0, 0xff, 0x55, 0}, {0x34d1, 0xff, 0x44, 0}, {0x34d2, 0xff, 0x11, 0}, {0x34d3, 0xff, 0x00, 0}, {0x34d4, 0xff, 0x00, 0},
    {0x306b, 0xe0, 0xe0, 0}, {0x306e, 0xe0, 0xe0, 0}, {0x3071, 0xe0, 0xe0, 0}, {0x3074, 0xe0, 0xe0, 0}, {0x308f, 0x01, 0x00, 0},
    {0x30e2, 0xc0, 0xc0, 0}, {0x3022, 0x3f, 0x10, 0}, {0x3023, 0x3f, 0x10, 0}, {0x3025, 0x3f, 0x10, 0}, {0x3026, 0x3f, 0x10, 0},
    {0x3474, 0xff, 0x00, 0}, {0x3475, 0xff, 0x00, 0}, {0x3476, 0xff, 0x00, 0},
};
// The switch in the jack (wcd_mbhc_initialise): it closes when something is plugged in. 2 uA to look at it, and 96 ms until it counts.
constexpr ChipSetting kJackSettings[] = {
    {0x31b1, 0x1f, 0x08, 0}, {0x3014, 0x7d, 0x3d, 0}, {0x3122, 0x0f, 0x06, 0}, {0x3120, 0x03, 0x02, 0}, {0x3015, 0x01, 0x01, 0},
    {0x3120, 0x80, 0x80, 0}, {0x3121, 0x03, 0x02, 0}, {0x3471, 0xff, 0x10, 0}, {0x346b, 0x10, 0x00, 0}, {0x3014, 0x80, 0x80, 0},
};

// Sound: first the chip's clocks and converters, then the supplies of its amplifiers and those (wcd938x.c and wcd-clsh-v2.c, both sides at
// once), in the mode CLS_AB_LOHIFI that alsa-ucm-conf wants for laptops, without the volume compressor. 0x30d3 and 0x30d6 are the
// amplifiers' gain: 0 to 24, 1.5 dB less each, and Linux's users get 4. The owner found 12 good and wanted a little more: 11, which is
// 10.5 dB below Linux.
constexpr uint8_t kEarGain = 0x20 | 11;
constexpr ChipSetting kEarOn[] = {
    {0x3408, 0x01, 0x01, 0}, {0x3008, 0x01, 0x01, 0}, {0x340d, 0x40, 0x00, 0}, {0x340e, 0x40, 0x00, 0}, {0x340f, 0x40, 0x00, 0},
    {0x3408, 0x02, 0x02, 0}, {0x3128, 0x10, 0x10, 0}, {0x3409, 0x03, 0x03, 0}, {0x344e, 0x0c, 0x0c, 0}, {0x30d9, 0x80, 0x00, 0},
    {0x3133, 0x1f, 0x02, 0}, {0x3136, 0x1f, 0x02, 0}, {0x3414, 0x03, 0x00, 0}, {0x30d3, 0x3f, kEarGain, 0}, {0x30d6, 0x3f, kEarGain, 0},
    {0x3008, 0x02, 0x00, 0}, {0x3008, 0x04, 0x04, 0}, {0x30a8, 0xf0, 0x80, 0}, {0x30af, 0xe0, 0xa0, 1}, {0x3099, 0x02, 0x02, 0},
    {0x3098, 0xff, 0x1c, 0}, {0x3138, 0x20, 0x20, 0}, {0x30bf, 0xf0, 0xc0, 0}, {0x30d1, 0x0e, 0x02, 0}, {0x30a5, 0xe0, 0xe0, 0},
    {0x3008, 0x40, 0x40, 1}, {0x30af, 0xe0, 0xe0, 1}, {0x30c7, 0x0f, 0x0a, 0}, {0x30c7, 0xf0, 0xa0, 1}, {0x3008, 0x08, 0x08, 0},
    {0x3008, 0x80, 0x80, 1}, {0x3098, 0xff, 0x3a, 1},
    {0x30af, 0xe0, 0xa0, 1}, {0x3098, 0xff, 0x1c, 0},  // as Linux leaves them after the second side
    {0x3009, 0x0c, 0x08, 0}, {0x3009, 0x30, 0x30, 0}, {0x3009, 0x0c, 0x04, 1}, {0x3465, 0x03, 0x03, 0}, {0x3466, 0x03, 0x03, 0},
    {0x3009, 0xc0, 0xc0, 20}, {0x313a, 0x02, 0x02, 0}, {0x3008, 0x02, 0x02, 0},
};
constexpr ChipSetting kEarOff[] = {
    {0x3009, 0xc0, 0x00, 20}, {0x3009, 0x30, 0x00, 0}, {0x3465, 0x03, 0x00, 0}, {0x3466, 0x03, 0x00, 0}, {0x3009, 0x0c, 0x00, 0},
    {0x30a5, 0xe0, 0xe0, 0}, {0x3008, 0x40, 0x00, 1}, {0x30af, 0xe0, 0xe0, 1}, {0x3008, 0x80, 0x00, 1}, {0x3098, 0xff, 0x3a, 1},
    {0x3138, 0x20, 0x00, 0}, {0x30bf, 0xf0, 0x80, 0}, {0x30d1, 0x0e, 0x06, 0}, {0x3008, 0x04, 0x00, 0}, {0x30a8, 0xf0, 0x70, 0},
    {0x3008, 0x08, 0x00, 0}, {0x3136, 0x1f, 0x01, 0}, {0x3008, 0x01, 0x00, 0}, {0x3408, 0x02, 0x00, 0}, {0x3408, 0x01, 0x00, 0},
};
// What the chip receives: samples left and right, and how loud they are about to get. Port, channels, and where they are in a frame.
struct EarPort { uint8_t port, channels, interval, across, bits, lane; };
constexpr EarPort kEarPorts[] = {{1, 0x3, 0x03, 0xf0, 0x01, 1}, {2, 0x1, 0x1f, 0x63, 0x07, 0}};
// The receiving part's registers: first for both sides, then the path of one side, whose right one is 0xc0 further.
struct EarSetting { uint16_t reg; uint8_t mask, bits; };
constexpr EarSetting kEarShared[] = {
    {0x180, 0xff, 0x05}, {0x188, 0xff, 0x06},  // the first channel to the left path, the second to the right one (1 to 4 are others)
    {0x028, 0x80, 0x80}, {0x03c, 0x80, 0x80}, {0x81c, 0x20, 0x00}, {0x85c, 0x20, 0x00},
    {0x200, 0x01, 0x01}, {0x220, 0xff, 0xc0}, {0x21c, 0x0f, 0x00}, {0x20c, 0x3f, 0x1c}, {0x208, 0x07, 0x00},
};
constexpr EarSetting kEarPath[] = {
    {0x434, 0x07, 0x02}, {0x404, 0x08, 0x08}, {0x408, 0x01, 0x01}, {0x400, 0x0f, 0x04},  // 48 kHz
    {0x400, 0x10, 0x10}, {0x440, 0x01, 0x01}, {0x40c, 0x03, 0x03}, {0x410, 0x03, 0x03},  // muted, its clock, no constant voltage
    {0x404, 0x40, 0x40}, {0x400, 0x20, 0x20},
};

// A headset's microphone. First its supply at 1.8 V, then the chip's own voltmeter on its contact, then its amplifier (15 dB, as in
// alsa-ucm-conf) and converter.
constexpr ChipSetting kMicPower[] = {{0x3409, 0xf0, 0xf0, 0}, {0x3408, 0x10, 0x10, 0}, {0x3417, 0x01, 0x01, 0}, {0x3023, 0xc0, 0x40, 1}};
// The built-in microphones hang on this chip too, though only with their supply, its first one (x1-asus-zenbook-a14.dtsi: MIC BIAS1).
constexpr ChipSetting kBuiltInOn[] = {{0x3409, 0xf0, 0xf0, 0}, {0x3408, 0x10, 0x10, 0}, {0x3417, 0x01, 0x01, 0}, {0x3022, 0xc0, 0x40, 1}};
constexpr ChipSetting kBuiltInOff[] = {{0x3022, 0xc0, 0x00, 0}, {0x3408, 0x10, 0x00, 0}, {0x3409, 0xf0, 0x00, 0}};
constexpr ChipSetting kMeasure[] = {
    {0x3120, 0x1c, 0x00, 0}, {0x3015, 0x80, 0x00, 0}, {0x3121, 0x70, 0x10, 0}, {0x3015, 0x80, 0x80, 0}, {0x3120, 0x08, 0x08, 0},
};
constexpr ChipSetting kMeasured[] = {{0x3120, 0x08, 0x00, 0}, {0x3015, 0x80, 0x00, 0}, {0x3023, 0xc0, 0x00, 0}, {0x3409, 0xf0, 0x00, 0}};
constexpr ChipSetting kMicOn[] = {
    {0x3127, 0x90, 0x00, 0}, {0x300f, 0x1f, 0x0a, 0}, {0x3408, 0x18, 0x18, 0}, {0x3457, 0x03, 0x02, 0}, {0x300f, 0x20, 0x20, 0},
    {0x3410, 0xf0, 0x30, 0}, {0x300f, 0x20, 0x00, 0}, {0x3405, 0xff, 0x00, 0},
};
constexpr ChipSetting kMicOff[] = {
    {0x3408, 0x08, 0x00, 0}, {0x3410, 0xf0, 0x00, 0}, {0x3408, 0x10, 0x00, 0}, {0x3023, 0xc0, 0x00, 0}, {0x3409, 0xf0, 0x00, 0},
};
constexpr int kHeadphoneMv = 75, kNothingMv = 1700;  // below: no microphone, that contact is ground; above: nothing there
constexpr uint32_t kMicGain = 26;                    // dB, of the digital path, as in alsa-ucm-conf

template<class Io>
class Headphones {
    Io &io;
    uint32_t checks = 0, checkMs = 0;  // how often to look for a microphone yet, and when
    uint32_t chip = 0;       // its place on the sending bus, or 0
    bool builtIn = false;    // the built-in microphones have their supply

    // The clocks inside one of the two codec parts, and its bus out of reset. from: where these registers start.
    void part(SoundBlock block, uint32_t from, uint32_t both) {
        change(io, block, from, both, both);
        if (block == kReceive) change(io, block, from + 4, 2, 0);
        change(io, block, from + 4, 1, 1);
        change(io, block, from + 8, 2, 2);
        change(io, block, from + 8, 1, 1);
        change(io, block, from + 8, 2, 0);
    }
    void reset(bool on) {
        io.write(kChipPin, 4, on ? 0 : 2);
        change(io, kChipPin, 0, 0x3ff, 7 << 6 | 1 << 9);
        io.sleepUs(on ? 30 : 100);
    }
    void path(uint32_t reg, uint32_t mask, uint32_t bits) { for (uint32_t i = 0; i < 2; ++i) change(io, kReceive, reg + 0xc0 * i, mask, bits); }
    bool streams(uint32_t set, bool run) {
        for (const EarPort &p : kEarPorts) {
            const uint32_t there = 0x100u * p.port, here = there - 0x100, channels = run ? p.channels : 0;
            receive.put(ear, there + 0x02, 0);
            receive.put(ear, there + 0x03, p.bits);
            receive.put(ear, there + 0x22 + 0x10 * set, p.interval);
            receive.put(ear, there + 0x24 + 0x10 * set, 0);
            receive.put(ear, there + 0x28 + 0x10 * set, p.lane);
            receive.put(ear, there + 0x20 + 0x10 * set, channels);
            io.write(kReceiveWire, 0x112c + here, p.bits);
            io.write(kReceiveWire, 0x1128 + here + 0x40 * set, p.lane);
            io.write(kReceiveWire, 0x1134 + here + 0x40 * set, p.across);
            io.write(kReceiveWire, 0x1124 + here + 0x40 * set, p.interval | channels << 24);
        }
        receive.put(ear, 0xe0 + 0x10 * set, 1);  // its clock
        return receive.change(set);
    }
    // The microphone's path, for left and right: both get the same.
    void heard(uint32_t reg, uint32_t mask, uint32_t bits) { for (uint32_t i = 0; i < 2; ++i) change(io, kSend, reg + 0x80 * i, mask, bits); }
    // It leaves the chip as the second channel of its first port, which is the bus' second.
    bool micStream(uint32_t set, bool run) {
        const uint32_t channels = run ? 2 : 0;
        send.put(chip, 0x102, 0);
        send.put(chip, 0x122 + 0x10 * set, 1);
        send.put(chip, 0x124 + 0x10 * set, 1);
        send.put(chip, 0x128 + 0x10 * set, 0);
        send.put(chip, 0x120 + 0x10 * set, channels);
        io.write(kSendWire, 0x1228 + 0x40 * set, 0);
        io.write(kSendWire, 0x1234 + 0x40 * set, 0xf0);
        io.write(kSendWire, 0x1224 + 0x40 * set, 1 | 1 << 8 | channels << 24);
        send.put(chip, 0xe0 + 0x10 * set, 1);  // its clock
        return send.change(set);
    }
    // How many millivolts there are on the microphone's contact, or -1.
    int measure() {
        all(kMicPower);
        io.sleepUs(10000);
        all(kMeasure);
        int mv = -1;
        for (uint32_t i = 0; i < 8 && mv < 0; ++i) {
            io.sleepUs(600);
            if ((get(0x3125) & 0xc0) == 0x40) mv = get(0x3126) * 25 / 2;
        }
        all(kMeasured);
        if (builtIn) all(kBuiltInOn);  // the clocks went off
        return mv;
    }
    // The chip's place on a bus. side: 3 sends, 4 receives.
    uint32_t find(SoundWire<Io> &wire, uint32_t side) {
        uint32_t found = 0;
        (void)wire.until(50, 2000, [&] {
            for (uint32_t device = 1; device <= 3 && !found; ++device)
                if ((wire.present() >> 2 * device & 3) && (wire.identity(device) & 0xf0ffffffff00) == 0x200217010d00 &&
                    (wire.identity(device) >> 40 & 15) == side) found = device;
            return found != 0;
        });
        return found;
    }
public:
    SoundWire<Io> send, receive;
    uint32_t ear = 0;        // its place on the receiving bus, or 0
    uint32_t lost = 0;       // registers that did not answer
    bool plugged = false, mic = false;  // something is in the jack; it has a microphone
    int mv = -1;                        // how that was found out

    explicit Headphones(Io &i) : io(i), send(i, kSendWire, kSendResets, 0x10), receive(i, kReceiveWire, kResets, 0xa0) {}

    int get(uint32_t reg) { return chip ? send.get(chip, reg) : -1; }
    // Some bits of a register of the chip.
    void set(uint32_t reg, uint32_t mask, uint32_t bits) {
        const int old = mask == 0xff ? 0 : get(reg);
        if (old < 0) ++lost;
        else send.put(chip, reg, (uint32_t(old) & ~mask) | bits);
    }
    template<uint32_t N> void all(const ChipSetting (&settings)[N]) {
        for (const ChipSetting &s : settings) {
            set(s.reg, s.mask, s.bits);
            if (s.ms) io.sleepUs(1000u * s.ms);
        }
    }

    // Starts both buses and the chip. False when it is not there or does not answer.
    bool open() {
        wakeVoice(io);
        // The sending bus also needs the voice part's bus clock (lpass-va-macro.c, has_swr_master). Undivided, out of reset, and on.
        for (uint32_t i = 0; i < 3; ++i) change(io, kVoice, 0xd0 + 4 * i, 0xee, 0xcc);
        change(io, kVoice, 0x08, 2, 2);
        change(io, kVoice, 0x08, 1, 1);
        change(io, kVoice, 0x08, 2, 0);
        change(io, kSend, 0x90, 1, 1);  // 9.6 MHz
        part(kSend, 0, 1);
        part(kReceive, 0x100, 3);
        change(io, kSlew, 0xa000, 0x3f3f, 0x1515);
        for (uint32_t i = 0; i < 6; ++i) pin(io, i, 1, i % 3 ? 2 : 0, 0, false);  // of each bus the clock and two data pins
        reset(true);
        const bool runs = send.start(), runsToo = receive.start();
        reset(false);
        chip = runs ? find(send, 3) : 0;
        ear = runsToo ? find(receive, 4) : 0;
        if (!chip || get(0x3404) < 0) return false;
        all(kChipSettings);
        all(kJackSettings);
        return !lost;
    }
    // Looks whether something was plugged in or out since the last time.
    bool changed() {
        const int seen = get(0x346e);
        if (seen < 0 || !(seen & 0x10)) return false;
        // What the chip waited for has come, so it has to wait for the opposite now. That takes 96 ms to come, so clearing afterwards
        // loses nothing, and clearing before could bring the same event again.
        const int waits = get(0x3014);
        if (waits < 0) return false;
        send.put(chip, 0x3014, uint32_t(waits) ^ 0x20);
        send.put(chip, 0x3471, 0x10);
        const bool now = waits & 0x20;
        if (plugged == now) return false;
        plugged = now;
        mic = false;
        checks = now ? 4 : 0;
        checkMs = 0;
        return true;
    }
    // Once in a while after that: looks for a microphone, when the plug has had time to go in all the way. True when it is decided.
    bool checked(uint32_t ms) {
        if (!checks) return false;
        if (checkMs && int32_t(ms - checkMs) < 0) return false;
        const bool due = checkMs != 0;
        checkMs = (ms + 500) | 1;
        if (!due) return false;
        mv = measure();
        mic = mv >= kHeadphoneMv && mv <= kNothingMv;
        checks = mic || (mv >= 0 && mv < kHeadphoneMv) ? 0 : checks - 1;
        return !checks;
    }
    // The microphone. What comes at first is noise, so it stays muted until unmute(), a tenth of a second later.
    bool listen() {
        lost = 0;
        all(kMicPower);
        all(kMicOn);
        const bool runs = micStream(1, true);
        io.write(kSend, 0xd4, 0);
        change(io, kSend, 0x42c, 0x3f, 0x0a);
        for (uint32_t i = 0; i < 2; ++i) {
            change(io, kSend, 0x100 + 8 * i, 0x0f, 2);
            change(io, kSend, 0x104 + 8 * i, 0x03, 1);
        }
        heard(0x404, 0x86, 0);     // analog
        heard(0x400, 0x1f, 0x14);  // 48 kHz, muted
        heard(0x400, 0x20, 0x20);  // its clock
        heard(0x404, 0x60, 0x40);  // nothing below 150 Hz
        heard(0x418, 0x03, 0x02);
        heard(0x418, 0x03, 0x01);
        io.sleepUs(6000);
        heard(0x40c, 0xff, kMicGain);
        return runs && !lost;
    }
    // The supply of the built-in microphones.
    void supply(bool on) {
        builtIn = on;
        if (on) all(kBuiltInOn);
        else all(kBuiltInOff);
    }
    void unmute() { heard(0x400, 0x10, 0); }
    void unlisten() {
        heard(0x400, 0x10, 0x10);
        heard(0x400, 0x20, 0);
        (void)micStream(0, false);
        all(kMicOff);
    }

    // Whether the chip answers on both sides.
    bool ready() { return chip && ear && get(0x3404) >= 0 && receive.get(ear, 0x50) >= 0; }
    // Sound can come out from here on. decibels: of the digital path, 0 is full scale.
    bool play(int decibels) {
        for (const EarSetting &s : kEarShared) change(io, kReceive, s.reg, s.mask, s.bits);
        for (const EarSetting &s : kEarPath) path(s.reg, s.mask, s.bits);
        volume(decibels);
        lost = 0;
        const bool runs = streams(1, true);
        if (runs) all(kEarOn);
        path(0x400, 0x10, 0);
        return runs && !lost;
    }
    void volume(int decibels) {
        const uint32_t v = uint32_t(decibels < -84 ? -84 : decibels < 0 ? decibels : 0) & 0xff;
        io.write(kReceive, 0x414, v);
        io.write(kReceive, 0x4d4, v);
    }
    // Silent. The chip goes on watching the jack.
    void stop() {
        path(0x400, 0x10, 0x10);
        io.sleepUs(20000);
        all(kEarOff);
        (void)streams(0, false);
        path(0x440, 0x01, 0);
        path(0x400, 0x20, 0);
        path(0x400, 0x40, 0x40);
        path(0x400, 0x40, 0);
        path(0x404, 0x40, 0);
        change(io, kReceive, 0x200, 0x01, 0);
    }
};

}  // namespace a14
