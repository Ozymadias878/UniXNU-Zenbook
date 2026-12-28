// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14Heat.h:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-heat.cpp -o /tmp/a14-heat && /tmp/a14-heat
#include "A14Heat.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <initializer_list>

using namespace a14;

// The laptop's controller as fixes/ec of brittosaji19/asus-zenbook-a14-linux measured it on a UX3407QA: the fan starts at 70 degrees and
// stops at 40, by the temperature it is told.
struct Ec {
    uint8_t regs[256] = {}, page = 0, reg = 0;
    unsigned writes = 0;
    bool dead = false, deaf = false, stuck = false, running = true;
    Ec() { regs[0] = 75; regs[1] = 38; regs[10] = 39; regs[11] = 38; turn(); }
    void turn() {
        if (regs[0] >= 70) running = true;
        if (regs[0] <= 40) running = false;
        const unsigned rpm = !running || stuck ? 0 : 2980 + (regs[0] > 70 ? 40 * (regs[0] - 70) : 0);
        regs[0x18] = uint8_t(rpm);
        regs[0x19] = uint8_t(rpm >> 8);
    }
    bool write(uint8_t address, const uint8_t *bytes, uint32_t length) {
        assert(address == 0x5b);
        if (dead) return false;
        if (length == 3) { assert(bytes[0] == 0x10); page = bytes[1]; reg = bytes[2]; return true; }
        // Nothing but the temperature may ever be written.
        assert(length == 2 && bytes[0] == 0x11 && page == 0xc6 && reg == 0);
        assert(bytes[1] >= 1 && bytes[1] < 180);        // Windows' own range
        ++writes;
        if (!deaf) regs[0] = bytes[1];
        turn();
        return true;
    }
    bool writeRead(uint8_t address, const uint8_t *bytes, uint32_t length, uint8_t *out, uint32_t count) {
        assert(address == 0x5b && length == 1 && bytes[0] == 0x11 && count == 1 && page == 0xc6);
        if (dead) return false;
        *out = regs[reg];
        return true;
    }
};

int main() {
    assert(sensorTemperature(1u << 21 | 564) == 564 && sensorTemperature(564) == kNoTemperature);
    assert(sensorTemperature(1u << 21 | 0xfec) == -20 && sensorTemperature(1u << 21 | 0x7ff) == kNoTemperature);
    {
        FanStory s;
        assert(s.tell() == 90);                         // nothing measured yet
        for (int t : {500, 500, 500, 780}) s.push(t);
        assert(s.tell() == 57);                         // one peak does not start the fan
        s.push(801);
        assert(s.tell() == 81);                         // but real heat counts at once
        s.push(kNoTemperature);
        assert(s.tell() == 90);
        for (int i = 0; i < 4; ++i) s.push(450);
        assert(s.tell() == 45);
        for (int t = -400; t <= 1500; ++t) {
            const int told = FanStory::degrees(t);
            assert(told >= 1 && told <= 120 && (t > 1200 || told * 10 >= t));      // never cooler than it is
            const int asleep = FanStory::asleep(t);
            assert(asleep == told || (asleep == 38 && t <= 490));
        }
        assert(FanStory::asleep(kNoTemperature) == 90 && FanStory::asleep(430) == 38 && FanStory::asleep(700) == 70);
    }
    {
        HeatLimit h;
        for (int i = 0; i < 100; ++i) assert(h.step(970, 50, true) == 100);
        assert(h.step(980, 50, true) == 90);
        for (int i = 0; i < 10; ++i) h.step(1000, 50, true);
        assert(h.percent == 50);
        for (int i = 0; i < 50; ++i) assert(h.step(950, 50, true) == 50);          // between the two: stays
        for (int i = 0; i < 30; ++i) h.step(800, 50, true);
        assert(h.percent == 100);
        for (int b : {50, 55, 57, 56, 57}) assert(h.step(600, b, true) == 100);     // the board: nothing below 58
        assert(h.step(600, 58, true) == 96 && h.step(600, 59, true) == 90 && h.step(600, 60, true) == 84 && h.step(600, 61, true) == 78);
        assert(h.step(600, 60, true) == 79 && h.step(600, 60, true) == 80);         // slowly back up
        for (int i = 0; i < 100; ++i) h.step(600, 61, true);
        assert(h.percent == 66);                                                    // the trim: 12 percent at the most
        for (int i = 0; i < 200; ++i) h.step(600, 59, true);
        assert(h.percent == 94);                                                    // steady, and at most 4 percent the other way
        assert(h.step(600, 61, true) < 92 && h.step(600, 62, true) < 82);
        for (int i = 0; i < 60; ++i) h.step(600, 60, true);
        for (int i = 0; i < 3; ++i) h.step(600, 63, true);                          // fast from 63
        assert(h.percent <= 66);
        for (int i = 0; i < 9; ++i) h.step(600, 63, true);
        assert(h.percent == 50 && h.step(600, 62, true) == 50 && h.step(600, 61, true) >= 66);      // and back to the level when it is cool again
        for (int i = 0; i < 9; ++i) h.step(600, 70, true);
        assert(h.percent == 50);
        for (int i = 0; i < 50; ++i) h.step(600, 50, true);
        assert(h.step(990, 50, true) == 90 && h.step(700, 50, true) == 90);         // a cool board does not lift the chip's limit
        for (int i = 0; i < 6; ++i) h.step(600, 50, true);
        assert(h.percent == 100);
        assert(h.step(600, 63, true) == 90);
        for (int i = 0; i < 6; ++i) h.step(600, 0, true);               // the EC says nothing any more
        assert(h.percent == 100);
        assert(h.step(850, 0, false) == 90);                                        // no fan: earlier
        assert(h.step(kNoTemperature, 0, true) == 50);
    }
    // Ten minutes of full load on many made-up laptops. The rule of a14-usb-42 to 48 swung between all and half of the clock.
    {
        struct Old {
            unsigned percent = 100, calm = 0;
            unsigned step(int, int board, bool) {
                if (board >= 62) { calm = 0; if (percent > 50) percent -= 10; }
                else if (board <= 59) { if (percent < 100 && ++calm >= 6) { calm = 0; percent += 10; } }
                else calm = 0;
                return percent;
            }
        };
        struct Result { double peak = 0, mean = 0, swing = 0; };
        const auto load = [](auto limit, double rise, double tau, double lag, double power, int every) {      // half seconds to the next reading
            Result r;
            double body = 52, sensor = 52, sum = 0, squares = 0;
            int board = 52;
            constexpr int kAll = 1200, kFrom = 400;
            for (int i = 0; i < kAll; ++i) {
                if (i % every == every - 1) board = int(sensor);
                const unsigned percent = limit.step(700, board, true);
                double speed = 1;
                if (percent < 100) {                    // the speeds the chip really has
                    double mhz = 710;
                    for (double m : {806., 998., 1190., 1440., 1670., 1920., 2188., 2611., 2707.}) if (m <= 29.76 * percent) mhz = m;
                    speed = mhz / 2976;
                }
                body += (44 + rise * std::pow(speed, power) - body) * 0.5 / tau;
                sensor += (body - sensor) * (lag > 0.5 ? 0.5 / lag : 1);
                if (sensor > r.peak) r.peak = sensor;
                if (i >= kFrom) { sum += speed; squares += speed * speed; }
            }
            r.mean = sum / (kAll - kFrom);
            r.swing = std::sqrt(std::fmax(0, squares / (kAll - kFrom) - r.mean * r.mean));
            return r;
        };
        double before = 0, now = 0, swungBefore = 0, swings = 0, hottest = 0;
        unsigned laptops = 0;
        for (double rise : {20., 24., 30., 40.}) for (double tau : {12., 25., 60.}) for (double lag : {1., 3., 6.}) for (double power : {1.3, 2.2}) {
            const Result a = load(Old{}, rise, tau, lag, power, 4), b = load(HeatLimit{}, rise, tau, lag, power, 1);
            assert(b.peak <= a.peak + 0.01);            // never hotter than before
            assert(b.swing < 0.13);
            before += a.mean; now += b.mean; swungBefore += a.swing; swings += b.swing; ++laptops;
            if (b.peak > hottest) hottest = b.peak;
        }
        std::printf("full load: speed %.0f%% before, %.0f%% now, swing %.0f%% before, %.0f%% now, hottest board %.1f C\n", 100 * before / laptops,
                    100 * now / laptops, 100 * swungBefore / laptops, 100 * swings / laptops, hottest);
        assert(now >= before && swings * 3 < swungBefore);
    }
    // The laptop: a model fitted to the full minutes of a14-usb-48, 49, 50 and 54 and to the speed tests before the last three, with the rules they
    // had and the times and temperatures of their logs. Part of the heat reaches the sensor's place in 6 s, the rest in minutes, and the sensor is
    // 8 s behind. Two loads: a minute on all cores, and the speed test with six tests on all cores, the last two of them heavy ones.
    // The rule of 54 (from 59 degrees, 7 percent for each degree more, a reading every two seconds) had 44 percent of the speed for ten seconds here
    // as on the laptop, and 65.7 degrees at the most. every: half seconds until the EC has a new value, which nobody has measured.
    for (int every : {1, 2, 4}) {
        struct Run { double least = 1, sum = 0, fifth = 0, peak = 0; int slow = 0; };
        const auto run = [every](double cold, int phase, bool tests) {
            HeatLimit limit;
            Run r;
            double quick = 0, slow = 0, sensor = cold;
            int board = int(cold);
            for (int i = 0; i < (tests ? 83 : 120); ++i) {
                if (i % every == phase % every) board = int(sensor);
                const unsigned percent = limit.step(850, board, true);
                double speed = 1;
                if (percent < 100) {
                    double mhz[2] = {710, 710};
                    for (double m : {806., 998., 1190., 1440., 1670., 1920., 2188., 2611., 2707., 2976.}) {
                        if (m <= 29.76 * percent) mhz[0] = m;
                        if (m <= 32.45 * percent) mhz[1] = m;
                    }
                    speed = (mhz[0] + mhz[1]) / (3244 + 3417);
                }
                const double heat = std::pow(speed, 2.68) * (!tests ? 1 : i < 42 ? 0.02 : i < 70 ? 0.92 : 2.20);     // one core, four tests, two heavy ones
                quick += (19.9 * heat - quick) * 0.5 / 6.3;
                slow += (14.7 * heat - slow) * 0.5 / 238;
                sensor += (cold + quick + slow - sensor) * 0.5 / 7.9;
                r.sum += speed;
                r.least = std::fmin(r.least, speed);
                r.slow += speed < 0.57;
                if (i >= 70 && i < 76) r.fifth += speed / 6;
                r.peak = std::fmax(r.peak, sensor);
            }
            return r;
        };
        double least = 1, sum = 0, fifth = 0, peak = 0, slow = 0;
        for (int phase = 0; phase < 4; ++phase) for (int start = 0; start < 3; ++start) {
            const Run minute = run((const double[]){53.1, 53.6, 53.6}[start], phase, false), tests = run((const double[]){44.9, 47.3, 46.3}[start], phase, true);
            least = std::fmin(least, minute.least);
            sum += minute.sum / 120 / 12;
            slow += minute.slow / 24.;
            fifth += tests.fifth / 12;
            peak = std::fmax(peak, std::fmax(minute.peak, tests.peak));
        }
        std::printf("the laptop, EC every %.1f s: a minute at %.0f%% on average, %.0f%% at least, %.1f s below 57%%, the speed test's fifth at %.0f%%, board %.1f C at most\n",
                    every / 2., 100 * sum, 100 * least, slow, 100 * fifth, peak);
        assert(sum > 0.65 && slow < 6 && fifth > 0.8 && peak < 65);
    }
    {
        Ec ec;
        FanController<Ec> fan{ec};
        FanTrust trust;
        assert(!trust.known());
        assert(fan.look() && fan.told == 75 && fan.rpm == 3180 && fan.board[1] == 39 && fan.boardTemperature() == 38 && fan.lookAtBoard() && fan.boardTemperature() == 38 && !ec.writes);
        const auto round = [&](uint8_t told) {
            const bool answered = fan.tell(told) && fan.look();
            trust.step(answered, fan.told == told, told, fan.rpm);
            return trust.known();
        };
        assert(round(45) && fan.rpm == 2980 && round(39) && fan.rpm == 0 && round(68) && fan.rpm == 0 && round(72) && fan.rpm > 2980);
        ec.dead = true;                                 // two lost rounds are nothing, the third is
        assert(round(60) && round(60) && !round(60));
        ec.dead = false;
        assert(round(60));
        ec.deaf = true;
        assert(round(61) && round(61) && !round(61));
        ec.deaf = false;
        ec.stuck = true;                                // a fan that does not turn although it is hot
        for (int i = 0; i < 5; ++i) assert(round(85));
        assert(!round(85));
        ec.stuck = false;
        assert(round(85));
    }
    {
        Danger d;
        for (int t : {1149, 1200, 1200, 1200, 1149, kNoTemperature, 1200, 1200, 1200, kNoTemperature}) assert(d.step(t) == Danger::kNothing);
        for (int i = 0; i < 3; ++i) assert(d.step(1150) == Danger::kNothing);
        assert(d.step(1150) == Danger::kShutDown);
        for (int i = 0; i < 59; ++i) assert(d.step(1160) == Danger::kNothing);     // once, and time to finish
        Danger cooled = d;
        assert(d.step(1160) == Danger::kCut);
        for (int i = 0; i < 100; ++i) assert(cooled.step(900) == Danger::kNothing);
    }
    {
        FanNews n;
        unsigned said = 0;
        for (int i = 0; i < 100; ++i) said += n.step(3286);
        assert(said == 1);
        assert(!n.step(3500) && n.step(3600) && !n.step(0));                       // small, large, too soon
        for (int i = 0; i < 3; ++i) assert(!n.step(0));
        assert(n.step(0) && !n.step(0));
    }
    puts("a14-heat: PASS");
}
