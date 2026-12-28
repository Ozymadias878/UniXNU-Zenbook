// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// The log that the audio processor's charging part keeps of the charger and the USB-C ports (GLINK channel PMIC_LOGS_ADSP_APPS), as in Linux's
// pmic_pdcharger_ulog.c: one question, and the answer is text of up to 8 KB. Asked every second at the start and again after a port changed,
// each time up to a fixed amount of text. An answer has only the newest 8 KB, which is less than one round of a charger that starts over, so
// close() asks 25 times a second for two such rounds, sixteen times in a start at most. Lines that were in an earlier answer are left out.
// A dock or a screen that takes its power from the laptop is asked about video only after that room is used up. So once the log says that such a
// device is connected, the questions go on for 12 s, and of the answers only the lines about that talk are kept. A charger never starts this.
// How much the processor writes can be set (SET_CHG_ULOG_PROP_REQ there): nothing, or all of it. See A14PortTalk.h for why.

namespace a14 {

class ChargeLog {
public:
#define A14_LOG_RARE __attribute__((noinline, cold, minsize))
    static constexpr uint32_t kOwner = 32778, kGet = 0x18, kSet = 0x19, kText = 8192, kMostBytes = 12 + kText;
    static constexpr uint32_t kGapMs = 1000, kStartMs = 45000, kAfterMs = 8000, kStartText = 48 * 1024, kMoreText = 24 * 1024, kMostText = 128 * 1024, kLine = 200;
    static constexpr uint32_t kCloseGapMs = 40, kCloseMs = 2200, kCloseText = 64 * 1024, kMostClose = 16, kWords = 8;
    static constexpr uint32_t kDockMs = 12000, kDockText = 16 * 1024, kMostDocks = 6;
    uint32_t answers = 0, odd = 0, printed = 0, sets = 0;       // for the log

    A14_LOG_RARE void look(uint32_t now) {
        if (now + kAfterMs > until) until = now + kAfterMs;
        const uint32_t more = printed + kMoreText;
        if (more > limit) limit = more < kMostText + extra ? more : kMostText + extra;
    }

    // Closely for a while, at most kMostClose times. This has its own room for text.
    A14_LOG_RARE bool close(uint32_t now) {
        if (closes >= kMostClose) return false;
        ++closes;
        closeUntil = now + kCloseMs;
        if (closeUntil > until) until = closeUntil;
        extra += kCloseText;
        if (limit < printed) limit = printed;
        limit += kCloseText;
        return true;
    }
    bool closely(uint32_t now) const { return closes && int32_t(closeUntil - now) > 0; }

    bool dock(uint32_t now) const { return docks && int32_t(dockUntil - now) > 0 && dockPrinted < docks * kDockText; }

    void restart() { level = ~0u; }                 // a new link

    // The question to send now, as a number of words in out[kWords], or 0. all: the processor should write all of its log, otherwise nothing.
    // load: ask as often as possible, to keep it busy; the answers aren't printed.
    // ask: whether other questions may be sent now.
    A14_LOG_RARE uint32_t next(uint32_t now, uint32_t *out, bool all, bool load, bool ask) {
        if (const uint32_t want = all ? 5 : 0; level != want) {
            level = want;
            out[0] = kOwner;
            out[1] = 1;
            out[2] = kSet;
            out[3] = 0;
            out[4] = out[5] = all ? ~0u : 0;        // the parts of the program
            out[6] = want;                          // 0 nothing, 4 the usual, 5 everything
            out[7] = 0;
            return 8;
        }
        silent = load;
        if (load) return pending && now - asked < 100 ? 0 : question(now, out);     // one at a time
        if (!all || !ask) return 0;
        if (dock(now)) return asked && now - asked < kCloseGapMs ? 0 : question(now, out);
        if (now > until || printed >= limit || (asked && now - asked < (closely(now) ? kCloseGapMs : kGapMs))) return 0;
        return question(now, out);
    }

    // Gives each line of an answer to say(const char *line), without what can't be printed.
    template<class Say>
    A14_LOG_RARE void answer(const uint8_t *data, uint32_t bytes, Say &&say) {
        if (bytes >= 12 && word(data) == kOwner && word(data + 8) == kSet) {
            ++sets;
            return;
        }
        if (bytes <= 12 || bytes > kMostBytes || word(data) != kOwner || word(data + 8) != kGet) {
            ++odd;
            return;
        }
        ++answers;
        pending = false;
        if (silent) return;
        char line[kLine + 1];
        uint32_t used = 0;
        for (uint32_t i = 12; i <= bytes; ++i) {
            const uint8_t c = i < bytes ? data[i] : 0;
            if (c >= 32 && c < 127) line[used++] = char(c);
            if ((c && c != '\n' && used < kLine) || !used) {
                if (!c) break;
                continue;
            }
            line[used] = 0;
            if (isNew(line)) {
                if (printed < limit) {
                    say(static_cast<const char *>(line));
                    printed += used;
                } else if (dock(asked) && video(line)) {
                    say(static_cast<const char *>(line));
                    dockPrinted += used;
                }
                // Something is connected and takes its power from the laptop.
                if (docks < kMostDocks && !dock(asked) && has(line, "ConnectStatus=1:") && has(line, "PowerDirection=1:")) {
                    ++docks;
                    dockUntil = asked + kDockMs;
                }
            }
            used = 0;
            if (!c) break;
        }
    }

private:
    uint32_t level = ~0u;
    bool silent = false, pending = false;
    uint32_t asked = 0, until = kStartMs, limit = kStartText, extra = 0, closes = 0, closeUntil = 0, docks = 0, dockUntil = 0, dockPrinted = 0;
    uint64_t last = 0;                              // the time of the newest line so far
    bool old = false;

    static bool has(const char *line, const char *what) {
        for (; *line; ++line) {
            uint32_t i = 0;
            while (what[i] && line[i] == what[i]) ++i;
            if (!what[i]) return true;
        }
        return false;
    }

    // "Msg[" has the kind of each message, "Header" its length, "PE run state" the steps, and the rest are the words for modes other than USB.
    A14_LOG_RARE static bool video(const char *line) {
        return has(line, "VDM") || has(line, "vdm") || has(line, "SVID") || has(line, "svid") || has(line, "AltMode") || has(line, "altmode") || has(line, "alt_mode") ||
               has(line, "DP ") || has(line, "dp_") || has(line, "Msg[") || has(line, "Header =") || has(line, "PE run state") || has(line, "pe_start_ams");
    }

    A14_LOG_RARE uint32_t question(uint32_t now, uint32_t *out) {
        asked = now ? now : 1;
        pending = true;
        out[0] = kOwner;
        out[1] = 1;
        out[2] = kGet;
        out[3] = kText;
        return 4;
    }

    // A line starts with its time, "0x" and 16 digits and ":". One without it belongs to the line before.
    A14_LOG_RARE bool isNew(const char *line) {
        uint64_t time = 0;
        if (line[0] != '0' || line[1] != 'x') return !old;
        for (uint32_t i = 2; i < 18; ++i) {
            const char c = line[i];
            const uint32_t digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 16;
            if (digit > 15) return !old;
            time = time << 4 | digit;
        }
        if (line[18] != ':') return !old;
        old = time < last;                          // two lines can have the same time
        if (!old) last = time;
        return !old;
    }
    static uint32_t word(const uint8_t *p) { return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
#undef A14_LOG_RARE
};

}  // namespace a14
