// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// macOS's side of the USB-C ports, which the audio processor looks after, on the battery's GLINK channel. Two parts, as in Linux:
// - pmic_glink_altmode.c: "tell me how the lines of a port are to be used", and "done" for each such message. The processor may wait for that.
//   In a14-usb-41, without it, the charger was not seen.
// - ucsi_glink.c, for the log: is something connected, and does it give power. The commands sent are "tell me about changes", "status of a
//   port" and "I have read that".
// Nothing here asks for a change of a port's power, role or mode, and the ports are never reset.

namespace a14 {

struct PortStatus {
    uint32_t word[3];
    bool connected() const { return word[0] >> 19 & 1; }
    bool gives() const { return connected() && word[0] >> 20 & 1; }     // the laptop gives power instead of taking it
    uint32_t mode() const { return word[0] >> 16 & 7; }                 // 1 plain USB, 2 BC 1.2, 3 power delivery, 4 1.5 A, 5 3 A
    uint32_t partner() const { return word[0] >> 29; }                  // 1 a computer or charger, 2 a device
    uint32_t request() const { return word[1]; }                        // what was agreed with the charger
    uint32_t charging() const { return word[2] & 3; }                   // 0 no, 1 as usual, 2 slowly, 3 very slowly
};

class PortTalk {
public:
#define A14_PORT_RARE __attribute__((noinline, cold, minsize))
    static constexpr uint32_t kOwner = 32779, kLines = 32780, kLinesWrite = 0x15, kLinesNews = 0x16, kOther = 32782, kAsk = 1, kRead = 0x11, kWrite = 0x12, kNews = 0x13, kPorts = 3;
    static constexpr uint32_t kOld = 48, kNew = 528;                    // the size of the UCSI memory before version 2 and since
    static constexpr uint32_t kMostBytes = 12 + kNew + 4;
    static constexpr uint32_t kPatienceMs = 2000, kGapMs = 100, kAgainMs = 30000, kRestMs = 3000, kLooks = 20;
    static constexpr uint32_t kQuickMs = 4000, kQuickMostMs = 75000, kCalmMs = 5000, kQuickAgainMs = 300000;
    // A charger that isn't accepted shows up anew about every 1040 ms. In a14-usb-46 it sent its offer twice, 2.0 ms apart, and the processor's
    // answer went out 1.2 to 1.3 ms after the first, so into the second, and was dropped. So the answer should come sooner or later. Four ways
    // to get there take turns, eight rounds each, and the one that worked is kept: the processor writes no log of the charging, which takes a
    // good part of that time; the same and it is kept awake; it writes all of the log; the same and it is asked for the log all the time.
    static constexpr uint32_t kChargerPort = 1, kLoopMs = 2500, kWayRounds = 8, kWays = 4;
    // In a14-usb-49 a charger was only ever accepted in its first talk after it was plugged in, never after it had started over, whatever the
    // way, and that first talk is the one the log never had. So the processor writes its log while the port is empty and for a charger's first
    // rounds, and fresh() says once that a charger is new, for reading that log closely. After those rounds the ways take turns as before.
    static constexpr uint32_t kFreshRounds = 2;
    // a14-usb-54 asked the battery without a pause during a new charger's first rounds, to slow the firmware's bus to the chip: no help.

    // A dock or a screen that takes DisplayPort on the second USB-C port, from "how to use the lines": the pins (3 and 5 all four lanes, 4 and 6 two
    // of them and USB 3), kScreen when it says that a screen is there, the way up, and from bit 8 on a number that grows with each message. 0
    // without one. A14Hdmi.cpp reads it.
    static constexpr uint32_t kScreen = 0x40, kScreenTurned = 0x80;
    uint32_t screen = 0, screens = 0;

    PortStatus port[kPorts] = {};
    bool known[kPorts] = {}, missing[kPorts] = {};
    uint32_t version = 0, cci = 0, failed = 0, lost = 0, news = 0, rounds = 0, lines = 0;      // for the log
    uint32_t loops = 0, first = 0, took = 0;                            // announcements in a row of the charger's port, the way to start with,
                                                                        // and the rounds that the last charger took

    A14_PORT_RARE void restart() {
        const uint32_t size = room;
        step = size ? kEnable : kFirst;
        listening = toldDone = 0;
        waiting = looks = 0;
        due = true;
    }

    // Whether to look at the link every few milliseconds instead of ten times a second. The processor waits for "done" while it talks to a
    // charger, which gives it some 30 ms for an answer. In a14-usb-44 a charger worked that came while the link was looked at every 3 ms, and
    // never later. A port that does not settle within 75 s gets this again after five minutes.
    A14_PORT_RARE bool quick(uint32_t now) {
        if (came) {
            came = false;
            loops = loops && now - loopAt < kLoopMs ? loops + 1 : 1;
            if (loops == 1) isFresh = true;
            loopAt = now;
        }
        if (stirred) {
            stirred = false;
            if (!quickNow || now - stirredAt >= kCalmMs || now - quickAt >= kQuickAgainMs) quickAt = now;
            quickNow = true;
            stirredAt = now;
        }
        return quickNow && now - stirredAt < kQuickMs && now - quickAt < kQuickMostMs;
    }

    uint32_t way() const { return (first + (loops ? (loops - 1) / kWayRounds : 0)) % kWays; }
    static bool verbose(uint32_t way) { return way >= 2; }              // the processor writes its log
    bool looping(uint32_t now) const { return loops && now - loopAt < kLoopMs; }
    bool logs() const { return loops <= kFreshRounds || verbose(way()); }
    bool fresh() {
        const bool is = isFresh;
        isFresh = false;
        return is;
    }
    bool awake(uint32_t now) const { return way() == 1 && looping(now); }
    bool load(uint32_t now) const { return way() == 3 && looping(now); }

    // Power comes in, so the charger was accepted. True when this is new.
    A14_PORT_RARE bool fed() {
        if (!loops) return false;
        first = way();
        took = loops;
        loops = 0;
        return true;
    }

    // Asks the processor to talk to docks and screens about video. Its firmware does that only once these four are on together: connected, the
    // partner changed, the power's direction, the kind of power (0x5804 in ppm_proccess_immediate_command of qcadsp8380.mbn). We had left out
    // the partner, so no dock was ever asked. Waits for something that takes power, so that a start and the drive's port see no difference.
    void wantVideo() { video = true; }
    bool videoAsked() const { return videoSent; }

    // The message to send now, as a number of bytes in out[kMostBytes / 4], or 0. now counts in ms.
    A14_PORT_RARE uint32_t next(uint32_t now, uint32_t *out) {
        // These don't wait for the rest: "done", and before all else "tell me".
        if (toldDone || !listening) {
            uint32_t which = 0;
            while (toldDone && !(toldDone >> which & 1)) ++which;
            out[0] = kLines;
            out[1] = kAsk;
            out[2] = kLinesWrite;
            out[3] = toldDone ? 0x11 : 0x10;
            out[4] = which;
            out[5] = 0;
            if (toldDone) toldDone &= toldDone - 1;
            else listening = 1;
            return 24;
        }
        if (step == kStopped) return 0;
        if (waiting) {
            if (now - since < kPatienceMs) return 0;
            waiting = 0;
            if (++lost >= 5) {
                step = kStopped;                                        // nobody there
                return 0;
            }
        }
        if (since && now - since < kGapMs) return 0;
        if (step == kIdle && video && !videoSent) step = kEnable;
        if (step == kIdle) {
            // At least 3 s between two rounds.
            if (rounds && now - asked < (due ? kRestMs : kAgainMs)) return 0;
            ++rounds;
            due = false;
            asked = now;
            at = 0;
            step = kStatus;
        }
        since = now ? now : 1;
        out[0] = kOwner;
        out[1] = kAsk;
        if (step == kFirst || looks) {
            waiting = out[2] = kRead;
            return 12;
        }
        for (uint32_t i = 3; i < kMostBytes / 4; ++i) out[i] = 0;
        waiting = out[2] = kWrite;
        // Tell about: a command is done, the charger, the kind of power, its direction, connected; for video also the partner.
        if (step == kEnable) videoSent = video;
        out[3 + 2] = step == kEnable ? 5 | 1u << 16 | 1u << 17 | 1u << 18 | 1u << 28 | 1u << 30 | (video ? 1u << 27 : 0) :
                     step == kStatus ? 0x12 | (at + 1) << 16 :
                     4 | 1u << 17 | (cci & 0xfe ? 1u << 16 : 0);
        return 12 + room + 4;
    }

    // Takes one message. The number of the port (from 1) whose status is new and differs, or 0.
    A14_PORT_RARE uint32_t answer(const uint8_t *data, uint32_t bytes) {
        if (bytes >= 16 && word(data, 0) == kLines && (word(data, 2) & 0xff) == kLinesNews) {
            ++lines;
            stirred = true;
            if (data[12] < kPorts) toldDone |= 1u << data[12];
            if (data[12] == kChargerPort && bytes >= 24) {
                const uint32_t pins = data[20] & 0x3f;
                const bool there = word(data, 2) >> 16 == 0xff01 && data[14] >= 2 && data[13] < 2 && pins;
                screens += there;
                screen = there ? pins | (data[20] & kScreen) | (data[13] ? kScreenTurned : 0) | screens << 8 : 0;
            }
            if (data[12] == kChargerPort) {
                if (data[14]) came = true;
                else loops = 0;                                           // nothing is in the port
            }
        }
        if (bytes >= 12 && word(data, 0) == kOther) stirred = true;     // comes with each change of the charger
        if (bytes < 12 || word(data, 0) != kOwner) return 0;
        const uint32_t what = word(data, 2);
        if (what == kNews) {
            ++news;
            // A command that is done makes news as well. Only a port counts, whose number is in here.
            if (step == kIdle && bytes >= 16 && word(data, 3) & 0xfe) due = true;
            return 0;
        }
        if (what != waiting || step == kStopped) return 0;
        waiting = lost = 0;
        if (what == kWrite) {
            if (bytes >= 16 && word(data, 3)) return give();
            looks = 1;                                                  // now read until it is done
            return 0;
        }
        if (bytes < 12 + kOld) return give();
        const uint8_t *memory = data + 12;
        if (step == kFirst) {
            version = word(memory, 0) & 0xffff;
            room = bytes > 12 + kNew ? kNew : kOld;
            step = kEnable;
            return 0;
        }
        const uint32_t is = word(memory, 1);
        if (!(is >> (step == kThanks ? 29 : 31) & 1)) {
            if (++looks > kLooks) return give();
            return 0;
        }
        looks = 0;
        if (step == kThanks) {
            step = after;
            return 0;
        }
        cci = is;
        after = kIdle;
        uint32_t changed = 0;
        const bool bad = is >> 30 & 1 || is >> 25 & 1;
        if (step == kStatus) {
            if (bad) missing[at] = !known[at];                          // one that has answered before is asked again in the next round
            else {
                const PortStatus now = {{word(memory, 4), word(memory, 5), word(memory, 6)}};
                // The lower half says what changed since the last question.
                const bool same = known[at] && !((now.word[0] ^ port[at].word[0]) >> 16) && now.word[1] == port[at].word[1] &&
                                  !((now.word[2] ^ port[at].word[2]) & 3);
                if (!same) changed = at + 1;
                port[at] = now;
                if (at == kChargerPort && now.gives()) wantVideo();
                known[at] = true;
            }
            while (++at < kPorts && missing[at]) {}
            if (at < kPorts) after = kStatus;
        } else if (bad) ++failed;
        step = kThanks;
        return changed;
    }

    // Whether this message says how to use a port's lines and differs from the last one for that port, for the log. The same one comes about once
    // a second with a charger that isn't accepted. A screen or a dock with one has the vendor ff01 and its pins and "plugged in" in byte 20.
    A14_PORT_RARE bool differs(const uint8_t *data, uint32_t bytes) {
        if (bytes < 24 || word(data, 0) != kLines || (word(data, 2) & 0xff) != kLinesNews || data[12] >= kPorts) return false;
        uint32_t *old = said[data[12]];
        const uint32_t is[4] = {word(data, 2), word(data, 3), word(data, 4), word(data, 5)};
        bool other = false;
        for (uint32_t i = 0; i < 4; ++i) {
            other |= old[i] != is[i];
            old[i] = is[i];
        }
        return other;
    }

private:
    uint32_t said[kPorts][4] = {};
    enum Step : uint32_t { kFirst, kEnable, kStatus, kThanks, kIdle, kStopped };
    uint32_t step = kFirst, after = kIdle, waiting = 0, since = 0, asked = 0, looks = 0, room = 0, at = 0, listening = 0, toldDone = 0;
    bool video = false, videoSent = false;
    bool due = true, stirred = false, quickNow = false, came = false, isFresh = false;
    uint32_t stirredAt = 0, quickAt = 0, loopAt = 0;

    // A command that failed is left out; the next round starts anew.
    uint32_t give() {
        ++failed;
        looks = 0;
        step = failed >= 10 ? kStopped : room ? kIdle : kFirst;
        return 0;
    }
    static uint32_t word(const uint8_t *from, uint32_t i) {
        from += 4 * i;
        return from[0] | uint32_t(from[1]) << 8 | uint32_t(from[2]) << 16 | uint32_t(from[3]) << 24;
    }
#undef A14_PORT_RARE
};

}  // namespace a14
