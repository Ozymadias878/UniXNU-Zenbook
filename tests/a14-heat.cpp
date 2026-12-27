// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14Heat.h:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-heat.cpp -o /tmp/a14-heat && /tmp/a14-heat
#include "A14Heat.h"
#include <cassert>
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

// The EC's commands: the register 0x30 starts one and is 0 again when it is done.
struct Commands {
    uint8_t regs[256] = {}, reg = 0, light = 7;
    unsigned looks = 0, slow = 0, commands = 0;
    bool dead = false;
    bool write(uint8_t address, const uint8_t *bytes, uint32_t length) {
        assert(address == 0x5b);
        if (dead) return false;
        if (length == 3) { assert(bytes[0] == 0x10 && bytes[1] == 0xc4 && bytes[2] >= 0x30 && bytes[2] <= 0x32); reg = bytes[2]; return true; }
        assert(length == 2 && bytes[0] == 0x11 && !regs[0x30]);     // nothing is written while it works
        regs[reg] = bytes[1];
        if (reg != 0x30) return true;
        // Nothing but the light may ever be set.
        assert(bytes[1] == 0x02 && regs[0x31] == 0x82);
        light = regs[0x32];
        looks = slow;
        ++commands;
        return true;
    }
    bool writeRead(uint8_t address, const uint8_t *bytes, uint32_t length, uint8_t *out, uint32_t count) {
        assert(address == 0x5b && length == 1 && bytes[0] == 0x11 && count == 1 && reg == 0x30);
        if (dead) return false;
        if (looks) --looks; else regs[0x30] = 0;
        *out = regs[0x30];
        return true;
    }
};

int main() {
    {
        Commands ec;
        LightPower<Commands> light{ec};
        unsigned slept = 0;
        const auto sleep = [&](unsigned ms) { slept += ms; };
        assert(light.set(100, sleep) && ec.light == 100 && !slept);
        ec.slow = 3;
        assert(light.set(0, sleep) && ec.light == 0 && slept == 15);
        ec.slow = 12;                                   // done, but later than anybody waits; the next one finds it busy
        assert(!light.set(255, sleep) && !light.set(9, sleep) && ec.commands == 3 && light.failures == 2);
        assert(light.set(8, sleep) == false || ec.light == 8);
        ec = {};
        assert(light.set(8, sleep) && ec.light == 8 && !light.failures);
        ec.dead = true;
        for (unsigned i = 0; i < 6; ++i) assert(!light.refused() && !light.set(1, sleep));
        assert(light.refused() && ec.light == 8);
    }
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
        assert(h.step(600, 62, true) == 90 && h.step(600, 60, true) == 90);         // the board
        for (int i = 0; i < 6; ++i) h.step(600, 59, true);
        assert(h.percent == 100);
        assert(h.step(850, 0, false) == 90);                                        // no fan: earlier
        assert(h.step(kNoTemperature, 0, true) == 50);
    }
    {
        Ec ec;
        FanController<Ec> fan{ec};
        FanTrust trust;
        assert(!trust.known());
        assert(fan.look() && fan.told == 75 && fan.rpm == 3180 && fan.board[1] == 39 && fan.boardTemperature() == 38 && !ec.writes);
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
