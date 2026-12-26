// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// What all sound registers have in common, and the SoundWire buses that the sound chips hang on: one for the speaker amplifiers, two for
// the headphone chip. None of it may be touched before the audio processor has turned on its clocks (A14SoundLink.h).
// From Linux: soundwire/qcom.c, soundwire/bus.c and stream.c, lpasscc-sc8280xp.c, pinctrl-lpass-lpi.c, hamoa.dtsi.
//
// Io: read(block, reg), write(block, reg, value), sleepUs(us).
namespace a14 {

// The register blocks. The first six are the speakers' and microphones', the others the headphone chip's.
enum SoundBlock : uint32_t { kPins, kSlew, kVoice, kSpeaker, kWire, kResets, kSend, kReceive, kSendWire, kReceiveWire, kSendResets, kChipPin, kSoundBlocks };
constexpr uint32_t kSoundBlockAt[kSoundBlocks] = {0x06e80000, 0x07250000, 0x06d44000, 0x06b00000, 0x06b10000, 0x06b6c000,
                                                  0x06ae0000, 0x06ac0000, 0x06d30000, 0x06ad0000, 0x06eac000, 0x0f1bf000};
constexpr uint32_t kSoundBlockBytes[kSoundBlocks] = {0x20000, 0x10000, 0x1000, 0x1000, 0x10000, 0x1000,
                                                     0x1000, 0x1000, 0x10000, 0x10000, 0x1000, 0x1000};

template<class Io>
void change(Io &io, uint32_t block, uint32_t reg, uint32_t mask, uint32_t bits)
{
    io.write(block, reg, (io.read(block, reg) & ~mask) | bits);
}
// function 0 is a plain output. pull: 0 none, 2 keeps its level. drive: 0 is 2 mA, 3 is 8 mA, 7 is 16 mA.
template<class Io>
void pin(Io &io, uint32_t pin, uint32_t function, uint32_t pull, uint32_t drive, bool output)
{
    change(io, kPins, 0x1000 * pin, 0x3ff, pull | function << 2 | drive << 6 | uint32_t(output) << 9);
}
// The voice part makes the frame clock for the others. Whoever comes second finds it running: starting it again would disturb the first.
template<class Io>
void wakeVoice(Io &io)
{
    if ((io.read(kVoice, 0x00) & 1) && (io.read(kVoice, 0x04) & 3) == 1 && (io.read(kVoice, 0x80) & 2)) return;
    change(io, kVoice, 0x00, 1, 1);
    change(io, kVoice, 0x04, 3, 3);
    change(io, kVoice, 0x04, 3, 1);
    change(io, kVoice, 0x80, 2, 2);
}

// One bus controller. resets, resetAt: the register that resets its clock.
template<class Io>
class SoundWire {
    Io &io;
    const uint32_t block, resets, resetAt;
    uint32_t depth = 0;
    uint8_t written = 0, number = 0;  // of the last write command and the last read command

    uint32_t read(uint32_t reg) const { return io.read(block, reg); }
    void write(uint32_t reg, uint32_t value) const { io.write(block, reg, value); }
public:
    uint32_t version = 0, size = 0, link = 0;
    uint32_t starts = 0;

    SoundWire(Io &i, uint32_t block, uint32_t resets, uint32_t resetAt) : io(i), block(block), resets(resets), resetAt(resetAt) {}

    template<class Test> bool until(uint32_t tries, uint32_t us, Test test) {
        for (; tries; --tries) {
            if (test()) return true;
            io.sleepUs(us);
        }
        return false;
    }
    // Returns whether the bus runs. Its devices have to be in reset, or to answer to nobody yet.
    bool start() {
        // The controller gives out numbers once. A device that was in reset needs a new one, so the controller starts afresh too, as in
        // Linux's swrm_runtime_resume. Without that it goes on showing the old numbers, and nobody listens to them.
        if (starts++) {
            io.sleepUs(5000);
            write(0x08, 1);
            io.sleepUs(100);
        }
        version = read(0);
        a14::change(io, resets, resetAt, 2, 2);
        io.sleepUs(10);
        a14::change(io, resets, resetAt, 2, 0);
        write(0x101c, 1 << 3 | 7);          // 50 rows, 16 columns
        write(0x500, 1);                    // finds the devices itself
        a14::change(io, block, 0x1048, 0x1fu << 17, 0x1fu << 17);
        write(0x18, 1);
        write(0x5060, 1);
        write(0x314, 1u << 31 | 7);
        write(0x04, 1);
        write(0x04, 2);
        write(0x5008, 0xffffffff);
        write(0x5004, 0);                   // no interrupts: nothing here listens for them
        write(0x04, 3);
        const bool runs = until(100, 500, [&] { return ((link = read(0x5064)) & 1) != 0; });
        size = read(0x100);
        depth = size >> 10 & 0x1f;
        return runs;
    }
    // Two bits for each device on the bus, 1 to 11: 1 is attached, 2 wants something.
    uint32_t present() const { return read(0x1090); }
    // The number of the device in place at, as the SoundWire standard has it.
    uint64_t identity(uint32_t at) const {
        const uint32_t high = read(0x530 + 8 * at), low = read(0x534 + 8 * at);
        return uint64_t(__builtin_bswap32(high)) << 16 | __builtin_bswap32(low) >> 16;
    }
    // One register of a device, or of all as device 15. Nothing says whether it arrived.
    void put(uint32_t device, uint32_t reg, uint32_t value) {
        written = written < 14 ? uint8_t(written + 1) : 0;
        (void)until(30, 500, [&] { return (read(0x5050) >> 8 & 0x1f) < (depth ? depth : 1); });
        write(0x5020, reg | (device == 15 ? 15u : written) << 16 | device << 20 | value << 24);
    }
    // One register of a device, or -1.
    int get(uint32_t device, uint32_t reg) {
        number = number < 14 ? uint8_t(number + 1) : 0;
        const uint32_t command = reg | uint32_t(number) << 16 | device << 20 | 1u << 24;
        if (!until(30, 500, [&] { return (read(0x5050) >> 8 & 0x1f) < (depth ? depth : 1); })) return -1;
        for (unsigned tries = 0; tries < 3; ++tries) {
            write(0x5024, command);
            io.sleepUs(250);
            if (!until(30, 500, [&] { return (read(0x5050) >> 16 & 0x1f) != 0; })) return -1;
            const uint32_t answer = read(0x5040);
            if ((answer >> 8 & 15) == number) return int(answer & 0xff);
            io.sleepUs(500);
            write(0x308, 1);
        }
        return -1;
    }
    // The bus has two sets of settings and changes from one to the other between two frames, in all devices at once.
    bool change(uint32_t set) {
        a14::change(io, block, 0x101c + 0x40 * set, 0xff, 1 << 3 | 7);
        put(15, 0x60 + 0x10 * set, 1 << 3 | 7);
        return until(20, 1000, [&] { return (read(0x104c) & 1) == set; });
    }
    uint32_t troubles() const { return read(0x5000); }  // since start(): 8 two spoke at once, 0x80 a command failed
};

}  // namespace a14
