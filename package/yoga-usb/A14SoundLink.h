// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// The messages between processors over shared memory (GLINK), unchanged from UniXNU-sheng.
#include "QcomGlink.c"

namespace a14 {

// What we ask the audio processor first: whether its sound framework is ready (as UniXNU-sheng ShengGpr.c), and then for the clocks and
// power that the speakers' registers need (as Linux's q6prm.c and the lpass_wsamacro node). Each question goes out once the one before has
// its answer, or a second has passed. No sound starts here, and no register is read (A14Speakers.h does that).
// The packets (GPR) are 32-bit words: size and version, who to and from, our port, theirs, a number that the answer repeats, what it is.
class SoundTalk {
public:
    static constexpr uint32_t kFramework = 1, kPower = 2, kPort = 0x2001, kHead = 6, kMost = 20;
    static constexpr uint32_t kAskState = 0x01001021, kState = 0x02001007, kAskPower = 0x0100100f, kPowered = 0x02001002;
    static constexpr uint32_t kPatienceMs = 1000, kPauseMs = 100, kMostAsks = 100;
    static constexpr uint32_t kSteps = 6;  // the framework, power for the registers, for the codec part, the clock of all, the amplifiers' clock,
                                          // and the one of the part that sends the headphones their sound

    uint32_t step = 0, asks = 0;
    uint32_t granted = 0;  // a bit for each step that was answered with yes
    bool waiting = false;

    // Only then may the speakers' registers be touched.
    bool powered() const { return step == kSteps && (granted & 0x1e) == 0x1e; }
    // And only then the headphone chip's.
    bool headphones() const { return powered() && (granted & 0x20); }

    bool done() const { return step >= kSteps || asks >= kMostAsks; }

    // The packet to send now, as a number of words in out[kMost], or 0. now counts in ms.
    uint32_t next(uint32_t now, uint32_t *out) {
        if (waiting && now - since >= kPatienceMs) waiting = false;  // no answer: ask again
        if (done() || waiting || now - since < (asks ? kPauseMs : 0)) return 0;
        ++asks;
        waiting = true;
        since = now;
        if (!step) return packet(out, kFramework, kAskState, kHead);
        // No memory of ours is used: address, handle, then the bytes that follow.
        static constexpr uint32_t what[kSteps - 1] = {1, 2, 0x30c, 0x314, 0x312};
        const uint32_t which = what[step - 1];
        const bool clock = which > 2;
        const uint32_t bytes = clock ? 20 : 4;
        uint32_t *w = out + kHead;
        w[0] = w[1] = w[2] = 0;
        w[3] = 16 + bytes;
        w[4] = kPower;
        w[5] = clock ? 0x0800102c : 0x08001032;
        w[6] = bytes;
        w[7] = 0;
        w[8] = which;
        if (clock) {  // one clock, at 19.2 MHz, not coupled, from the usual source
            w[8] = 1;
            w[9] = which;
            w[10] = 19200000;
            w[11] = 1;
            w[12] = 0;
        }
        return packet(out, kPower, kAskPower, kHead + 8 + bytes / 4);
    }

    // Takes one packet. True when it answers the question that is out.
    bool answer(uint32_t now, const uint32_t *in, uint32_t words) {
        if (words < kHead || (in[0] & 0xff) != 0x60 || in[0] >> 8 < 4 * kHead || in[0] >> 8 > 4 * words) return false;
        if (!waiting || (in[1] & 0xffff) != (3 | 2 << 8) || in[3] != kPort || in[4] != asks) return false;
        waiting = false;
        since = now;
        // The framework says 1 when it is ready, and is asked again until then. The rest is asked once: the log has the answers.
        // Its payload: what was asked, then the status, which is 0 for yes.
        if (step && in[5] == kPowered && in[0] >> 8 >= 4 * kHead + 8 && !in[kHead + 1]) granted |= 1u << step;
        if (step || (in[5] == kState && in[0] >> 8 >= 4 * kHead + 4 && in[kHead] == 1)) ++step;
        return true;
    }

private:
    uint32_t since = 0;

    uint32_t packet(uint32_t *out, uint32_t to, uint32_t what, uint32_t words) const {
        out[0] = (4 * words) << 8 | 0x60;
        out[1] = 2 | 3 << 8;  // to the audio processor, from us
        out[2] = kPort;
        out[3] = to;
        out[4] = asks;
        out[5] = what;
        return words;
    }
};

}  // namespace a14
