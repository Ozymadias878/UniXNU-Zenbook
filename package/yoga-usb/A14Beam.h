// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tells when a picture can be copied to the panel's memory without tearing. The display controller reads that memory row by row, sixty times
// a second, and a copy that crosses the row being read shows the top of one picture above the bottom of another. The controller counts the
// rows it sends (Linux: dpu_hw_intf.c, INTF_LINE_COUNT), and a copy takes a fifth of a refresh. So a copy that begins when the last fifth of
// the panel is being read stays behind the reader until the refresh ends, and then ahead of the next one down to the last row. Nothing in
// the controller is changed but the switch of that counter. No kernel dependencies: tests/a14-beam.cpp runs it against a model on the host.
//
// Bus: uint32_t display(uint32_t reg), void display(uint32_t reg, uint32_t value)   the controller, from 0xae01000
//      uint32_t clocks(uint32_t reg)                                                its clock controller, from 0xaf00000
//      uint64_t now()   nanoseconds;   void sleep(uint32_t us);
//      void pause(uint32_t us)   without giving the core away;   void say(const char *format, ...)
#pragma once
#include <stdint.h>

namespace a14 {
template<class Bus>
struct Beam {
    static constexpr uint32_t kOutputs = 9, kFirstOutput = 0x34000, kOutputStep = 0x1000;   // dpu_9_2_x1e80100.h, INTF_0 to INTF_8
    static constexpr uint32_t kEnable = 0, kHsync = 0x8, kVsyncPeriod = 0xc, kShowStart = 0x1c, kShowEnd = 0x24, kCountOn = 0xa8, kLine = 0xb0;
    static constexpr uint32_t kMarginUs = 300;     // for threads that start late
    Bus &bus;
    bool on = false;
    uint32_t output = 0, total = 0, first = 0, height = 0, lineNs = 0;
    uint32_t leastUs = 2000, mostUs = 6000;        // what copies take
    uint32_t stuck = 0;
    uint32_t oversleptUs = 0;                      // how late a sleep ends, at worst
    // For the log.
    uint32_t waits = 0, waitedUs = 0, missed = 0, early = 0, late = 0;
    uint64_t begun = 0;                            // what refreshBegan said last
    uint32_t came[4] = {}, again = 0;              // pictures by the quarter of the refresh they came in; and more than one in a refresh

    uint32_t line() { return bus.display(output + kLine) & 0xffff; }
    // Rows since the panel's first row was read; from `height` on, nothing is being read.
    uint32_t place() { return (line() + total - first % total) % total; }

    // Finds the output that feeds a panel of `rows` rows (the picture memory may lack a few of them) and times its refresh.
    bool find(uint32_t rows) {
        const uint32_t power = bus.clocks(0x9000), registers = bus.clocks(0x80a8), core = bus.clocks(0x800c), vsync = bus.clocks(0x8024);
        bus.say("A14 beam: display power=%x clocks=%x/%x/%x\n", power, registers, core, vsync);
        // A register of a block without a clock never answers. Bit 31: the power is on; the clock is off.
        if (!(power >> 31) || registers >> 31 || core >> 31) return false;
        for (uint32_t i = 0; i < kOutputs; ++i) {
            const uint32_t at = kFirstOutput + i * kOutputStep;
            if (!(bus.display(at + kEnable) & 1)) continue;
            const uint32_t row = bus.display(at + kHsync) >> 16, all = bus.display(at + kVsyncPeriod);
            const uint32_t start = bus.display(at + kShowStart), end = bus.display(at + kShowEnd);
            const uint32_t shown = row && end > start ? (end - start + row) / row : 0;
            bus.say("A14 beam: output %u row=%u refresh=%u shows %u to %u, %u rows of %u, counting=%x at %u\n", i, row, all, start, end, shown,
                    row ? all / row : 0, bus.display(at + kCountOn), bus.display(at + kLine));
            if (shown + 8 < rows || shown > rows + 8 || all / row <= shown || all / row > 0x8000) continue;
            output = at;
            total = all / row;
            first = start / row;
            height = shown;
            break;
        }
        if (!output) return false;
        const uint32_t before = line();
        bus.sleep(1000);
        if (line() == before) bus.display(output + kCountOn, 3);
        uint64_t ns = 0, lines = 0;
        for (uint32_t i = 0; i < 40 && lines < 4 * total; ++i) {
            const uint64_t since = bus.now();
            const uint32_t from = line();
            bus.sleep(3000);
            const uint32_t to = line();
            const uint64_t took = bus.now() - since;
            if (took > 6000000) continue;      // it might have gone round
            ns += took;
            lines += (to % total + total - from % total) % total;
        }
        lineNs = lines ? uint32_t(ns / lines) : 0;
        const uint64_t refreshUs = uint64_t(lineNs) * total / 1000;
        on = refreshUs > 5000 && refreshUs < 40000;
        bus.say("A14 beam: a row takes %u ns, a refresh %u us, now at %u of %u: %s\n", lineNs, uint32_t(refreshUs), place(), total,
                on ? "pictures wait for it" : "not used");
        return on;
    }

    // When the panel began the refresh that it is in, by bus.now(); 0 when that is not known. macOS plans its pictures by the differences,
    // so a refresh has one beginning, however often it is asked for.
    uint64_t refreshBegan() {
        if (!on) return 0;
        const uint32_t at = place();
        const uint64_t when = bus.now() - uint64_t(at) * lineNs;
        ++came[at * 4 / total];
        if (begun && when < begun + uint64_t(total) * lineNs / 2) { ++again; return begun; }
        return begun = when;
    }

    // How many rows from now a copy may begin; 0: at once.
    uint32_t rowsToWait(uint32_t at) const {
        const uint32_t least = uint32_t(uint64_t(leastUs) * 850 / lineNs), most = uint32_t(uint64_t(mostUs) * 1000 / lineNs);
        const uint32_t margin = kMarginUs * 1000 / lineNs;
        if (most + margin >= height) return 0;     // a copy slower than the panel tears whenever it begins
        const uint32_t open = least < height ? height - least : 0, close = total > margin ? total - margin : 0;
        if (at >= open && at <= close) return 0;
        return (open + 1 + total - at) % total;
    }
    // The time in which a copy may begin. A picture of the panel's own size is copied in less than half a millisecond, and the panel rests for
    // another half between two refreshes, so there it is shorter than a sleep may be late. Then the sleep ends early, and the rest is watched.
    uint32_t openUs() const {
        const uint32_t closed = rowsToWait(0);
        return closed ? uint32_t(uint64_t(total - closed) * lineNs / 1000) : 0;
    }
    void sleepRows(uint32_t rows) {
        const uint32_t us = uint32_t(uint64_t(rows) * lineNs / 1000) + 1, open = openUs();
        const uint32_t spare = oversleptUs * 2 < open ? 0 : oversleptUs < 1500 ? oversleptUs + 100 : 1600;
        uint64_t before = bus.now();
        const uint64_t until = before + uint64_t(us) * 1000;
        if (us > spare) {
            bus.sleep(us - spare);
            const uint64_t now = bus.now(), slept = (now - before) / 1000;
            const uint32_t over = slept > us - spare ? uint32_t(slept - (us - spare)) : 0;
            oversleptUs = over > oversleptUs ? over : oversleptUs - (oversleptUs - over) / 64;
            before = now;
        }
        for (; spare && before < until; before = bus.now()) bus.pause(20);
    }
    // Returns when a copy may begin, with the place of the reader.
    uint32_t wait() {
        if (!on) return 0;
        const uint64_t since = bus.now();
        uint32_t at = place();
        for (unsigned tries = 0;; ++tries) {
            const uint32_t rows = rowsToWait(at);
            if (!rows) break;
            if (tries == 4) { ++missed; break; }
            sleepRows(rows);
            const uint32_t then = place();
            stuck = then == at ? stuck + 1 : 0;
            if (stuck == 8) {
                on = false;
                bus.say("A14 beam: the counter stands still at %u, pictures do not wait any more\n", at);
                break;
            }
            at = then;
        }
        ++waits;
        waitedUs += uint32_t((bus.now() - since) / 1000);
        return at;
    }
    // A copy that began at place `at` took this long.
    void copied(uint32_t at, uint32_t us) {
        if (!on) return;
        const uint32_t rows = uint32_t(uint64_t(us) * 1000 / lineNs);
        if (at < height && rows < height - at) ++early;            // overtook the reader
        if (rows > total - at + height) ++late;                    // the next refresh overtook it
        leastUs = us < leastUs ? us : leastUs + (us - leastUs + 255) / 256;   // the clocks of the cores change, so a fast copy may follow slow ones
        mostUs = us > mostUs ? us : mostUs - (mostUs - us) / 64;
    }
};
}
