// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// The log that the audio processor's charging part keeps of the charger and the USB-C ports (GLINK channel PMIC_LOGS_ADSP_APPS), as in Linux's
// pmic_pdcharger_ulog.c: one question, and the answer is text of up to 8 KB. Asked every second at the start and again after a port changed,
// each time up to a fixed amount of text.

namespace a14 {

class ChargeLog {
public:
#define A14_LOG_RARE __attribute__((noinline, cold, minsize))
    static constexpr uint32_t kOwner = 32778, kGet = 0x18, kText = 8192, kMostBytes = 12 + kText;
    static constexpr uint32_t kGapMs = 1000, kStartMs = 45000, kAfterMs = 8000, kStartText = 48 * 1024, kMoreText = 24 * 1024, kMostText = 128 * 1024, kLine = 200;
    uint32_t answers = 0, odd = 0, printed = 0;     // for the log

    A14_LOG_RARE void look(uint32_t now) {
        if (now + kAfterMs > until) until = now + kAfterMs;
        const uint32_t more = printed + kMoreText;
        if (more > limit) limit = more < kMostText ? more : kMostText;
    }

    // The question to send now, as a number of words in out[4], or 0.
    A14_LOG_RARE uint32_t next(uint32_t now, uint32_t *out) {
        if (now > until || printed >= limit || (asked && now - asked < kGapMs)) return 0;
        asked = now ? now : 1;
        out[0] = kOwner;
        out[1] = 1;
        out[2] = kGet;
        out[3] = kText;
        return 4;
    }

    // Gives each line of an answer to say(const char *line), without what can't be printed.
    template<class Say>
    A14_LOG_RARE void answer(const uint8_t *data, uint32_t bytes, Say &&say) {
        if (bytes <= 12 || bytes > kMostBytes || word(data) != kOwner || word(data + 8) != kGet) {
            ++odd;
            return;
        }
        ++answers;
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
            if (printed < limit) say(static_cast<const char *>(line));
            printed += used;
            used = 0;
            if (!c) break;
        }
    }

private:
    uint32_t asked = 0, until = kStartMs, limit = kStartText;
    static uint32_t word(const uint8_t *p) { return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
#undef A14_LOG_RARE
};

}  // namespace a14
