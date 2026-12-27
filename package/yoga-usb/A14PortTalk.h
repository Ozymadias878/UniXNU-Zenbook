// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// macOS's side of the USB-C ports, which the audio processor looks after, on the battery's GLINK channel. Two parts, as in Linux:
// - pmic_glink_altmode.c: "tell me how the lines of a port are to be used", and "done" for each such message. The processor may wait for that.
//   In a14-usb-41, without it, the charger was not seen.
// - ucsi_glink.c, for the log: is something connected, and does it give power. The commands sent are "tell me about changes", "status of a
//   port" and "I have read that".
// Nothing here asks for a change of a port's power, role or mode. One port is reset, once, when a charger on it starts over again and again:
// the second one, never the one with the drive that macOS runs from.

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
    static constexpr uint32_t kQuickMs = 4000, kQuickMostMs = 30000, kCalmMs = 5000, kQuickAgainMs = 300000;
    // A charger that isn't accepted shows up anew about every 1040 ms (a14-usb-45). Counted in such rounds: the processor is kept awake, the
    // charging log is read closely, and then the port is reset.
    static constexpr uint32_t kChargerPort = 1, kLoopMs = 2500, kAwakeRounds = 12, kLogRound = 2, kResetRound = 14, kLogAgainRound = 15;

    PortStatus port[kPorts] = {};
    bool known[kPorts] = {}, missing[kPorts] = {};
    uint32_t version = 0, cci = 0, failed = 0, lost = 0, news = 0, rounds = 0, lines = 0;      // for the log
    uint32_t loops = 0, resets = 0;                                     // times in a row that the charger's port was announced, and resets sent

    A14_PORT_RARE void restart() {
        const uint32_t size = room;
        step = size ? kEnable : kFirst;
        listening = toldDone = 0;
        waiting = looks = 0;
        due = true;
    }

    // Whether to look at the link every few milliseconds instead of ten times a second. The processor waits for "done" while it talks to a
    // charger, which gives it some 30 ms for an answer. In a14-usb-44 a charger worked that came while the link was looked at every 3 ms, and
    // never later. A port that doesn't settle within half a minute gets this again after five minutes.
    A14_PORT_RARE bool quick(uint32_t now) {
        if (came) {
            came = false;
            loops = loops && now - loopAt < kLoopMs ? loops + 1 : 1;
            loopAt = now;
            fresh = true;
            if (loops == kResetRound && !resets) resetDue = true;
        }
        if (stirred) {
            stirred = false;
            if (!quickNow || now - stirredAt >= kCalmMs || now - quickAt >= kQuickAgainMs) quickAt = now;
            quickNow = true;
            stirredAt = now;
        }
        return quickNow && now - stirredAt < kQuickMs && now - quickAt < kQuickMostMs;
    }

    // Whether to ring at the processor each time the link is looked at. Its log says that it goes to a lower power mode 125 ms after a port
    // starts over, which is just before the charger's offer comes.
    bool awake(uint32_t now) const { return loops && loops <= kAwakeRounds && now - loopAt < kLoopMs; }

    // Whether the charging log should be read closely from now on. Says so once per round that asks for it.
    A14_PORT_RARE bool closely() {
        const bool now = fresh && (loops == kLogRound || loops == kLogAgainRound);
        fresh = false;
        return now;
    }

    // Power comes in, so the charger was accepted.
    void fed() { loops = 0; resetDue = false; }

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
        if (step == kIdle && resetDue) {
            resetDue = false;
            ++resets;
            step = kReset;
        }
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
        // Tell about: a command is done, the charger, the kind of power, its direction, connected.
        out[3 + 2] = step == kEnable ? 5 | 1u << 16 | 1u << 17 | 1u << 18 | 1u << 28 | 1u << 30 :
                     step == kStatus ? 0x12 | (at + 1) << 16 :
                     step == kReset ? 3 | (kChargerPort + 1) << 16 | 1u << 23 :     // a hard reset of this port
                     4 | 1u << 17 | (cci & 0xfe ? 1u << 16 : 0);
        return 12 + room + 4;
    }

    // Takes one message. The number of the port (from 1) whose status is new and differs, or 0.
    A14_PORT_RARE uint32_t answer(const uint8_t *data, uint32_t bytes) {
        if (bytes >= 16 && word(data, 0) == kLines && (word(data, 2) & 0xff) == kLinesNews) {
            ++lines;
            stirred = true;
            if (data[12] < kPorts) toldDone |= 1u << data[12];
            if (data[12] == kChargerPort) {
                if (data[14]) came = true;
                else fed();                                             // nothing is in the port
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
            if (bad) missing[at] = true;
            else {
                const PortStatus now = {{word(memory, 4), word(memory, 5), word(memory, 6)}};
                // The lower half says what changed since the last question.
                const bool same = known[at] && !((now.word[0] ^ port[at].word[0]) >> 16) && now.word[1] == port[at].word[1] &&
                                  !((now.word[2] ^ port[at].word[2]) & 3);
                if (!same) changed = at + 1;
                port[at] = now;
                known[at] = true;
            }
            while (++at < kPorts && missing[at]) {}
            if (at < kPorts) after = kStatus;
        } else if (bad) ++failed;
        step = kThanks;
        return changed;
    }

private:
    enum Step : uint32_t { kFirst, kEnable, kStatus, kReset, kThanks, kIdle, kStopped };
    uint32_t step = kFirst, after = kIdle, waiting = 0, since = 0, asked = 0, looks = 0, room = 0, at = 0, listening = 0, toldDone = 0;
    bool due = true, stirred = false, quickNow = false, came = false, fresh = false, resetDue = false;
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
