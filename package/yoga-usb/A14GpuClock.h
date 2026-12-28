// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs the GPU at its full clock while there is much to draw, and at a low one while there is nothing. The GPU's own management processor
// (GMU) changes clock, voltage and memory speed together when it is asked for another level of the table that it got at the start
// (YogaGpuBringup.h). No kernel dependencies: tests/a14-gpu-clock.cpp runs it against a model on the host.
#pragma once
#include <stdint.h>

namespace a14 {
// Which level to run at, from how busy the GPU was since the last look.
struct GpuPace {
    static constexpr uint32_t kMuch = 30, kLittle = 12;            // percent
    // Light work of half a second in all, such as a blinking cursor, is done at the low clock. A look with kLittle there ends that.
    static constexpr uint32_t kCalmUs = 300000, kLight = 6, kLightUs = 500000;
    // Work that takes less than kEasy percent of half a second at the top clock has room at the usual one. A single look with kMuch does not
    // lead back up then: it takes kMuch over kSteadyUs, or one look with kFull.
    static constexpr uint32_t kEasy = 21, kFull = 70, kSteadyUs = 48000;
    // `careful`: every way down from the top counts as easy work, the low clock leads to the usual one first, and kFull has to last this long,
    // about a refresh of the screen. Without it one job of 2.4 ms after a quiet moment brought half a second of the top clock (a14-usb-54:
    // 54 percent of the time at 5 to 11 percent of work).
    static constexpr uint32_t kFullUs = 16000;
    static constexpr int kHot = 900, kCool = 850;                  // tenths of a degree; Linux slows down at 95 degrees
    static constexpr int kVeryHot = 980, kLessHot = 920;
    uint32_t low, usual, top;   // levels
    uint32_t now;
    uint32_t calmUs = 0, sinceUs = 0, sumUs = 0;    // sum: busy in the half second that began `since` ago
    uint32_t nearUs = 0, nearBusyUs = 0;            // the same for the last kSteadyUs
    bool easy = false;                              // came down from the top because the work was easy
    bool hot = false, veryHot = false;
    bool careful = false;
    uint32_t fullUs = 0;

    uint32_t next(uint32_t busyUs, uint32_t us, int temperature) {
        hot = temperature >= (hot ? kCool : kHot);
        veryHot = temperature >= (veryHot ? kLessHot : kVeryHot);
        const uint32_t percent = us ? uint32_t(uint64_t(busyUs) * 100 / us) : 0;
        sinceUs += us;
        sumUs += busyUs;
        const bool full = sinceUs >= kLightUs, light = full && uint64_t(sumUs) * 100 < uint64_t(sinceUs) * kLight;
        const bool easyNow = full && now == top && uint64_t(sumUs) * 100 < uint64_t(sinceUs) * kEasy;
        if (full) sinceUs = sumUs = 0;
        nearUs += us;
        nearBusyUs += busyUs;
        bool steady = false;
        if (nearUs >= kSteadyUs) {
            steady = uint64_t(nearBusyUs) * 100 >= uint64_t(nearUs) * kMuch;
            nearUs = nearBusyUs = 0;
        }
        fullUs = percent >= kFull ? fullUs + us : 0;
        const bool lasts = fullUs >= (careful ? kFullUs : 1);
        const bool up = easy ? (steady && !(careful && now == low)) || lasts : percent >= kMuch;
        calmUs = percent < kLittle ? calmUs + us : 0;
        if (light) {
            now = low;
            easy = careful;
        } else if (easyNow && top != usual) {
            now = usual;
            easy = true;
            nearUs = nearBusyUs = 0;
        } else if (up) {
            if (now != top) sinceUs = sumUs = 0;            // what comes now is measured at the top clock
            now = top;
            easy = false;
        }
        else if ((percent >= kLittle && now == low) || (now == top && calmUs >= kCalmUs)) {
            now = usual;
            if (careful) {
                easy = true;
                nearUs = nearBusyUs = 0;
            }
        }
        if (hot && now == top) now = usual;
        if (veryHot) now = low;
        return now;
    }
    // How long until the next look.
    uint32_t pauseUs() const { return now == low ? 32000 : 8000; }
};

// Asks the GMU for a level. Bus: read(at), write(at, value) for the memory it shares with us (32-bit words, `at` in bytes), ring(),
// and pause(us). As a6xx_hfi_set_freq in Linux; the queues are set up in YogaGpuBringup.h.
template<class Bus>
struct GmuMail {
    static constexpr uint32_t kOut = 24, kIn = 72, kOutWords = 4096, kInWords = 8192, kWords = 1024;
    static constexpr uint32_t kRead = 40, kWrite = 44, kVote = 30, kSlumber = 33;
    Bus &bus;
    uint32_t number = 0x800;

    // 0: done.
    int vote(uint32_t level) { return ask(kVote, 1, level, level, 4); }
    // Before the GPU goes off (a6xx_hfi_send_prep_slumber).
    int slumber() { return ask(kSlumber, 0, 0, 0, 3); }
    int ask(uint32_t what, uint32_t a, uint32_t b, uint32_t c, uint32_t words) {
        uint32_t at = bus.read(kOut + kWrite);
        if (at >= kWords || bus.read(kOut + kRead) != at) return -1;    // the last question still lies there
        number = 0x800 | ((number + 1) & 0x7ff);
        const uint32_t question[4] = {number << 20 | words << 8 | what, a, b, c};
        for (uint32_t word : question) {
            bus.write(kOutWords + 4 * at, word);
            at = (at + 1) % kWords;
        }
        bus.write(kOut + kWrite, at);
        bus.ring();
        for (unsigned tries = 0; tries < 100; ++tries) {
            uint32_t from = bus.read(kIn + kRead);
            const uint32_t to = bus.read(kIn + kWrite);
            if (from >= kWords || to >= kWords) return -2;
            while (from != to) {
                const auto word = [&](uint32_t i) { return bus.read(kInWords + 4 * ((from + i) % kWords)); };
                const uint32_t length = word(0) >> 8 & 0xff, answers = word(1) >> 20, result = word(2);
                from = (from + (length ? (length + 3) & ~3u : 4)) % kWords;
                bus.write(kIn + kRead, from);
                if (answers == number) return result ? -3 : 0;
            }
            bus.pause(100);
        }
        return -4;
    }
};
}
