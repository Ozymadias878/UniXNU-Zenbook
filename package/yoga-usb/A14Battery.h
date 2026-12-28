// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// The battery, as the audio processor's battery manager reports it (GLINK channel PMIC_RTR_ADSP_APPS, as Linux's qcom_battmgr.c for x1e80100).
// Nothing here changes how the battery is charged: the only messages sent are "tell me about changes" and two questions.
// A message is 32-bit words: owner, kind, what it is, and then its content.

namespace a14 {

// What macOS gets to see.
struct BatteryReading {
    bool external, charging, discharging, full, warm;  // warm: the temperature is a real one
    int percent, millivolts, milliamps;     // milliamps: above 0 while the battery takes charge
    int centidegrees;
    int nowMah, fullMah, designMah, cycles, health;  // health: what is left of the design, in percent; 0 is unknown
    int minutes;                            // to empty or to full, -1 while that is unknown
    uint32_t state, power, source, left;  // as they came, for the log; left in mWh, or in mAh
    int rate;                               // as it came: mW or mA, below 0 while the A14's battery is used
    bool inMah;
};

class BatteryTalk {
public:
    static constexpr uint32_t kOwner = 32778, kAsk = 1, kTell = 2, kStatus = 1, kWatch = 4, kNews = 7, kInfo = 9;
    static constexpr uint32_t kMost = 7;                                // words of a question
    static constexpr uint32_t kPatienceMs = 2000, kGapMs = 300, kStatusMs = 30000, kLowStatusMs = 10000, kInfoMs = 600000;
    static constexpr uint32_t kUsualMillivolts = 11610;                 // the A14's firmware does not say it: three cells of 3.87 V

    BatteryReading reading = {};
    char model[32] = {};
    uint32_t answers = 0, lost = 0, news = 0, strange = 0;              // for the log

    // How old the reading is.
    uint32_t age(uint32_t now) const { return now - statusAt; }

    // The link came up again, or macOS slept: everything is asked anew.
    void refresh() { infoDue = statusDue = true; waiting = 0; }
    void restart() { refresh(); watched = false; slow = 0; }

    // The question to send now, as a number of words in out[kMost], or 0. now counts in ms.
    uint32_t next(uint32_t now, uint32_t *out) {
        if (waiting && now - since >= kPatienceMs) {
            ++lost;
            if (waiting == kWatch) watched = true;                      // it only saves waiting, so it is not asked for again
            if (slow < 5) ++slow;
            waiting = 0;
        }
        if (waiting || (since && now - since < (slow < 5 ? kGapMs : kStatusMs))) return 0;
        if (!infoDue && now - infoAt >= kInfoMs) infoDue = true;
        if (!statusDue && now - statusAt >= (reading.percent <= 5 ? kLowStatusMs : kStatusMs)) statusDue = true;
        waiting = !watched ? kWatch : infoDue ? kInfo : statusDue ? kStatus : 0;
        if (!waiting) return 0;
        since = now ? now : 1;
        out[0] = kOwner;
        out[1] = waiting == kWatch ? kTell : kAsk;
        out[2] = waiting;
        for (uint32_t i = 3; i < kMost; ++i) out[i] = 0;                // battery 0, and no limits of our own
        return waiting == kWatch ? kMost : 4;
    }

    // Takes one message. True when there is a new reading.
    bool answer(uint32_t now, const uint8_t *data, uint32_t bytes) {
        if (bytes < 12 || word(data, 0) != kOwner) return false;        // the USB-C part talks here too
        const uint32_t what = word(data, 2);
        const uint8_t *content = data + 12;
        const uint32_t room = bytes - 12;
        if (what == kNews) {
            if (room < 4) return false;
            ++news;
            if ((word(content, 0) & 0xff) == 0x81) infoDue = true;      // another battery, or it learned its size anew
            statusDue = true;
            return false;
        }
        const bool fits = what == kWatch || (what == kInfo && room >= kInfoBytes) || (what == kStatus && room >= 28);
        if (!fits) {
            ++strange;
            return false;
        }
        if (what == waiting) waiting = slow = 0;
        ++answers;
        if (what == kWatch) {
            watched = true;
            return false;
        }
        if (what == kInfo) {
            inMah = word(content, 0) == 1;
            design = known(word(content, 1));
            whole = known(word(content, 2));
            volts = known(word(content, 4));
            cycles = known(word(content, 7));
            copyName(content + 68);
            infoDue = false;
            infoAt = now;
            return false;
        }
        statusDue = false;
        statusAt = now;
        return status(content);
    }

private:
    static constexpr uint32_t kInfoBytes = 724;                         // up to the last field; some firmware adds a word
    uint32_t waiting = 0, since = 0, infoAt = 0, statusAt = 0, slow = 0;
    uint32_t design = 0, whole = 0, volts = 0, cycles = 0;
    uint32_t samples = 0;
    int64_t meanMilliwatts = 0;
    bool watched = false, infoDue = true, statusDue = true, have = false, inMah = false;

    static uint32_t word(const uint8_t *at, uint32_t i) {
        at += 4 * i;
        return at[0] | uint32_t(at[1]) << 8 | uint32_t(at[2]) << 16 | uint32_t(at[3]) << 24;
    }
    // The firmware says all ones when it does not know. No laptop battery has 1000 Wh.
    static uint32_t known(uint32_t value) { return value < 1000000 ? value : 0; }

    void copyName(const uint8_t *from) {
        // Some firmware puts the length first.
        const uint32_t skip = from[0] && from[0] < 32 ? 1 : 0;
        uint32_t i = 0;
        for (; i < sizeof model - 1 && from[i + skip] >= 32 && from[i + skip] < 127; ++i) model[i] = char(from[i + skip]);
        model[i] = 0;
    }
    int toMah(uint32_t value, uint32_t millivolts) const {
        if (inMah || !value) return int(value);
        if (!millivolts) millivolts = kUsualMillivolts;
        return int(uint64_t(value) * 1000 / millivolts);
    }

    bool status(const uint8_t *content) {
        const uint32_t size = whole ? whole : design, left = word(content, 1), voltage = known(word(content, 3));
        if (!size || left >= 1000000) return false;                     // 0 percent would read as an empty battery
        BatteryReading r = {};
        r.state = word(content, 0);
        r.power = word(content, 4);
        r.source = word(content, 5);
        r.left = left;
        r.rate = int(word(content, 2));
        r.inMah = inMah;
        r.discharging = r.state & 1;
        r.charging = !r.discharging && r.state & 2;
        r.external = r.power & 1 || r.charging;
        const uint32_t percent = (200 * left / size + 1) / 2;
        r.percent = int(percent > 100 ? 100 : percent);
        r.full = r.external && !r.charging && !r.discharging && r.percent >= 95;
        r.millivolts = int(voltage);
        // The rate in mW (or mA) comes without a sign on most firmware.
        const int32_t raw = int32_t(word(content, 2));
        int64_t rate = raw < 0 ? -int64_t(raw) : raw;
        if (rate >= 1000000 || !(r.charging || r.discharging)) rate = 0;
        r.milliamps = int(inMah ? rate : voltage ? rate * 1000 / voltage : 0) * (r.discharging ? -1 : 1);
        r.centidegrees = int32_t(word(content, 6));
        r.warm = r.centidegrees > -4000 && r.centidegrees < 10000 && r.centidegrees;
        r.nowMah = toMah(left, volts);
        r.fullMah = toMah(size, volts);
        r.designMah = toMah(design, volts);
        r.cycles = int(cycles);
        r.health = design && whole ? int(whole >= design ? 100 : 100ull * whole / design) : 0;

        // The rate jumps, so the time left goes by a mean, which starts anew when the direction changes.
        if (!have || r.charging != reading.charging || r.discharging != reading.discharging) samples = 0;
        meanMilliwatts = samples ? meanMilliwatts + (rate - meanMilliwatts) / 4 : rate;
        if (rate) ++samples;
        r.minutes = -1;
        const int64_t rest = r.charging ? int64_t(size) - left : left;
        if (samples >= 2 && meanMilliwatts > 0 && rest >= 0 && rest * 60 / meanMilliwatts < 6000)
            r.minutes = int(rest * 60 / meanMilliwatts);
        reading = r;
        have = true;
        return true;
    }
};

// When macOS should go to sleep because the battery is almost empty. The files are saved before a sleep, and the battery runs out later. Three
// readings in a row have to say so, at least 10 s apart, and after a wake there is a minute to connect the charger.
// When the laptop is still awake at 1 percent, because the sleep did not happen or someone goes on working, macOS shuts down while it still can.
// That needs a voltage that fits, 3.5 V for each of the three cells: a wrong level alone must not close anyone's programs.
class LowBattery {
public:
    enum What : uint8_t { Nothing, Sleep, ShutDown };
    static constexpr int kEmptyPercent = 1, kEmptyMillivolts = 10500;
    static constexpr int kPercent = 3;
    static constexpr uint32_t kReadings = 3, kApartMs = 9000, kAgainMs = 60000;

    What step(uint32_t now, const BatteryReading &r) {
        if (r.external || !r.discharging || r.percent > kPercent) {
            count = empty = 0;
            return Nothing;
        }
        if (count && now - last < kApartMs) return Nothing;
        last = now;
        empty = r.percent <= kEmptyPercent && r.millivolts && r.millivolts < kEmptyMillivolts ? empty + 1 : 0;
        if (empty == kReadings) return ShutDown;            // once
        if (++count < kReadings || (asked && now - askedAt < kAgainMs)) return Nothing;
        count = 0;
        asked = true;
        askedAt = now;
        return Sleep;
    }

private:
    uint32_t count = 0, empty = 0, last = 0, askedAt = 0;
    bool asked = false;
};

}  // namespace a14
