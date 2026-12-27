// SPDX-License-Identifier: BSD-2-Clause-Patent
// Temperatures and the fan. The laptop's own controller (EC) runs the fan, from a temperature that the system has to tell it: in Windows the
// firmware's ACPI code does (\_SB.FECI._DSM function 1). Without that the EC keeps the value it started with. No kernel dependencies:
// tests/a14-heat.cpp runs this against a model of the EC.
#pragma once
#include <stdint.h>

namespace a14 {
constexpr int kNoTemperature = -9999;      // all temperatures here are in tenths of a degree

// One sensor's status word (Linux tsens-v2.c): bits 11:0 signed, bit 21 valid.
inline int sensorTemperature(uint32_t raw) {
    const int value = int(raw << 20) >> 20;
    return raw >> 21 & 1 && value >= -400 && value <= 1500 ? value : kNoTemperature;
}

// What the fan's controller is told. The fan starts at about 70 degrees and then runs until 40, so one short peak would keep it on for long:
// below kSharp it gets the average of the last two seconds. Always whole degrees, rounded up.
struct FanStory {
    static constexpr int kSharp = 800, kSilent = 90;
    static constexpr unsigned kKept = 4;
    int kept[kKept] = {}, count = 0, at = 0;

    void push(int hottest) {
        kept[at] = hottest;
        at = (at + 1) % int(kKept);
        if (count < int(kKept)) ++count;
    }
    // Sensors that say nothing count as hot: the fan has to run then.
    uint8_t tell() const {
        int sum = 0, most = kNoTemperature;
        for (int i = 0; i < count; ++i) {
            if (kept[i] == kNoTemperature) return kSilent;
            sum += kept[i];
            if (kept[i] > most) most = kept[i];
        }
        return count ? degrees(most >= kSharp ? most : sum / count) : kSilent;
    }
    static uint8_t degrees(int tenths) {
        return tenths == kNoTemperature ? uint8_t(kSilent) : tenths <= 10 ? 1 : tenths >= 1200 ? 120 : uint8_t((tenths + 9) / 10);
    }
    // In sleep the other cores are off and nothing makes heat. A running fan stops at 40 degrees, and normal rest is a little above that.
    static uint8_t asleep(int hottest) {
        const uint8_t real = degrees(hottest);
        return real < 50 && real > 38 ? 38 : real;
    }
};

// The highest CPU clock, as a share of the top one. The chip protects itself near its own limit; this keeps it from getting there.
// The limits of Windows (ACPI): 62 degrees on the EC's first sensor, on the board, with half the clock as the least.
struct HeatLimit {
    static constexpr unsigned kLeast = 50, kStep = 10;
    static constexpr int kHot = 980, kCool = 920, kBoardHot = 62, kBoardCool = 59;
    static constexpr int kCareful = 850, kCarefulCool = 790;     // while it is not known whether the fan runs
    unsigned percent = 100, calm = 0;

    // Every half second. board: whole degrees, 0 when unknown.
    unsigned step(int hottest, int board, bool fanKnown) {
        const int hot = fanKnown ? kHot : kCareful, cool = fanKnown ? kCool : kCarefulCool;
        if (hottest == kNoTemperature) {               // blind: the least heat that still works
            calm = 0;
            percent = kLeast;
        } else if (hottest >= hot || board >= kBoardHot) {
            calm = 0;
            if (percent > kLeast) percent -= kStep;
        } else if (hottest <= cool && board <= kBoardCool) {
            if (percent < 100 && ++calm >= 6) {        // three seconds a step on the way back
                calm = 0;
                percent += kStep;
            }
        } else calm = 0;
        return percent;
    }
};

// The last resort. a14-usb-42 showed that the firmware leaves the critical limits of these sensors open, so nothing here may count on them.
// Linux and Windows (ACPI) turn the laptop off at 115 degrees too.
struct Danger {
    static constexpr int kCritical = 1150;
    static constexpr unsigned kSure = 4, kPatience = 60;         // half seconds: a single wrong value turns nothing off
    enum Step { kNothing, kShutDown, kCut };
    unsigned hot = 0, since = 0;
    bool leaving = false;

    // Every half second. Shut down in order first. Cut the power if that takes too long and it is still as hot.
    Step step(int hottest) {
        hot = hottest >= kCritical ? hot + 1 : 0;                // silent sensors are HeatLimit's business
        if (!leaving) {
            leaving = hot >= kSure;
            return leaving ? kShutDown : kNothing;
        }
        return ++since >= kPatience && hot >= kSure ? kCut : kNothing;
    }
};

// Which changes of the fan's speed the log names.
struct FanNews {
    static constexpr unsigned kApart = 5, kStep = 300;           // looks, two seconds apart, and rpm
    unsigned last = 0, looks = 0;

    bool step(unsigned rpm) {
        if (looks < kApart) ++looks;
        const unsigned change = rpm > last ? rpm - last : last - rpm;
        if (looks < kApart || (change < kStep && !rpm == !last)) return false;
        looks = 0;
        last = rpm;
        return true;
    }
};

// The EC's registers over I2C (ACPI \_SB.I2C6.ECRB and ECWB): the page and the register first, then the value.
// Bus: write(address, bytes, length) and writeRead(address, bytes, length, out, length).
template <class Bus> struct FanController {
    static constexpr uint8_t kAddress = 0x5b, kSelect = 0x10, kValue = 0x11, kSensors = 0xc6;
    static constexpr uint8_t kTold = 0x00, kBoard[3] = {0x01, 0x0a, 0x0b}, kSpeedLow = 0x18, kSpeedHigh = 0x19;
    Bus &bus;
    uint8_t told = 0, board[3] = {};
    uint16_t rpm = 0;

    bool read(uint8_t reg, uint8_t &value) {
        const uint8_t select[3] = {kSelect, kSensors, reg};
        return bus.write(kAddress, select, sizeof select) && bus.writeRead(kAddress, &kValue, 1, &value, 1);
    }
    // The only one of these registers that is ever written.
    bool tell(uint8_t temperature) {
        const uint8_t select[3] = {kSelect, kSensors, kTold}, value[2] = {kValue, temperature};
        return bus.write(kAddress, select, sizeof select) && bus.write(kAddress, value, sizeof value);
    }
    bool look() {
        uint8_t low, high;
        if (!read(kTold, told) || !read(kSpeedLow, low) || !read(kSpeedHigh, high)) return false;
        rpm = uint16_t(low | high << 8);
        for (unsigned i = 0; i < 3; ++i) if (!read(kBoard[i], board[i])) return false;
        return true;
    }
    int boardTemperature() const { return board[0] < 120 ? board[0] : 0; }
};

// The power of the light under the keys, 0 to 255: the EC's command 2, 0x82, sent as the firmware's own ECCW does (ACPI, \_SB.I2C6). The
// firmware uses only 0, 85, 170 and 255. sleep(ms) waits.
template <class Bus> struct LightPower {
    static constexpr uint8_t kAddress = 0x5b, kSelect = 0x10, kValue = 0x11, kCommands = 0xc4;
    static constexpr uint8_t kCommand = 0x30, kWhat = 0x31, kArgument = 0x32, kSet = 0x02, kLight = 0x82;
    static constexpr unsigned kLooks = 5, kLookMs = 5, kGiveUp = 6;
    Bus &bus;
    unsigned failures = 0;                  // in a row

    bool select(uint8_t reg) {
        const uint8_t bytes[3] = {kSelect, kCommands, reg};
        return bus.write(kAddress, bytes, sizeof bytes);
    }
    bool write(uint8_t reg, uint8_t value) {
        const uint8_t bytes[2] = {kValue, value};
        return select(reg) && bus.write(kAddress, bytes, sizeof bytes);
    }
    // The EC sets the command back to 0 when it has done it.
    template <class Sleep> bool idle(Sleep sleep) {
        for (unsigned i = 0; i < kLooks; ++i) {
            uint8_t busy = 1;
            if (!select(kCommand) || !bus.writeRead(kAddress, &kValue, 1, &busy, 1)) return false;
            if (!busy) return true;
            sleep(kLookMs);
        }
        return false;
    }
    template <class Sleep> bool set(uint8_t power, Sleep sleep) {
        const bool good = idle(sleep) && write(kWhat, kLight) && write(kArgument, power) && write(kCommand, kSet) && idle(sleep);
        failures = good ? 0 : failures + 1;
        return good;
    }
    bool refused() const { return failures >= kGiveUp; }
};

// Whether the fan does what it should. It is known to while the EC answers, keeps what it is told, and turns the fan when it is hot.
struct FanTrust {
    static constexpr unsigned kPatience = 3, kSpinUp = 6;       // looks, two seconds apart
    unsigned failures = kPatience, still = 0;                   // not known before the first answer

    void step(bool answered, bool kept, uint8_t told, uint16_t rpm) {
        failures = answered && kept ? 0 : failures < 1000 ? failures + 1 : failures;
        still = !answered || told < 80 || rpm ? 0 : still < 1000 ? still + 1 : still;
    }
    bool known() const { return failures < kPatience && still < kSpinUp; }
};
}
