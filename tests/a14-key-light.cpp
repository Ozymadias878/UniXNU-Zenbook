// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-key-light.cpp && ./a.out
#include "A14KeyLight.h"
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static int wrong;
#define CHECK(x) do { if (!(x)) { ++wrong; std::printf("line %d: %s\n", __LINE__, #x); } } while (0)

struct Rig {
    a14::KeyLight light;
    a14::LightKey key;
    uint64_t us = 1000000;
    std::string sent;
    uint64_t keyboardUs = 0;
    int power = -1, powers = 0;
    bool answers = true;       // the keyboard takes reports
    // macOS: its brightness from 0 to 16 sixteenths, and when a key press reaches it, and what CoreBrightness makes of it.
    bool macos = true;
    int steps = 0, presses = 0;
    std::vector<std::pair<uint64_t, int>> way;
    unsigned lateUs = 50000;
    uint8_t bits = 0;

    void level(uint32_t v) { const uint8_t r[] = {1, uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24), 0xf4, 1, 0, 0}; last = light.set(r, sizeof r); }
    void on(uint8_t v) { const uint8_t r[] = {3, v, 0, 0, 0, 0}; last = light.set(r, sizeof r); }
    bool last = false;
    // CoreBrightness keeps quiet when the value for the device stays the same, and the keys then start from the old step.
    uint32_t told = ~0u;
    int known = 0;
    void apply() {
        const uint32_t v = steps ? uint32_t(std::lround(1 + steps / 16.0 * (a14::KeyLight::kMost - 1))) : 0;
        if (v == told) return;
        told = v;
        known = steps;
        if (!steps) { on(0); return; }
        level(v);
        on(1);
    }
    void run(unsigned ms) {
        for (const uint64_t end = us + ms * 1000ull; us < end; us += 1000) {
            key.tick(us, light, [&](uint8_t now) {
                if (now) { ++presses; CHECK(!bits); if (macos) way.push_back({us + lateUs, now == 1 ? 1 : -1}); }
                bits = now;
            });
            while (!way.empty() && way.front().first <= us) {
                steps = std::min(16, std::max(0, known + way.front().second));
                way.erase(way.begin());
                apply();
            }
            light.tick(us, [&](const uint8_t *b, uint32_t n) {
                CHECK(n <= a14::KeyLight::kReport);
                // The greeting and the start come before every level; G and S here.
                if (n == 15) sent += "G";
                else if (n == 3 && b[0] == 0xd0 && b[1] == 0x8f && b[2] == 1) sent += "S";
                else for (uint32_t i = 0; i < n; ++i) { char t[4]; std::snprintf(t, sizeof t, "%02x", b[i]); sent += t; }
                if (n == 4 || !answers) sent += answers ? " " : "! ";
                if (n == 4) keyboardUs = us;
                return answers;
            }, [&](uint8_t p) {
                CHECK(us >= keyboardUs + 40000 || !p);      // or the level would replace it
                power = p;
                ++powers;
            });
        }
    }
    std::string took() { std::string s; s.swap(sent); return s; }
};

// The controller has the exact brightness, always after the keyboard's level.
static void exact()
{
    Rig r;
    for (uint8_t level = 0; level < 4; ++level) CHECK(a14::KeyLight::powerOf(a14::KeyLight::valueOf(level)) == 85 * level);
    CHECK(a14::KeyLight::powerOf(0) == 0 && a14::KeyLight::powerOf(1) == 1 && a14::KeyLight::powerOf(a14::KeyLight::kMost) == 255);
    int before = 0;
    for (int step = 1; step <= 16; ++step) {
        r.steps = step; r.apply(); r.run(100);
        CHECK(r.took().size() == 0 || r.light.showing() == a14::KeyLight::levelOf(r.light.value()));
        CHECK(r.power >= before + 13 && r.power <= before + 18);
        if (step == 16) CHECK(r.power == 255);
        before = r.power;
    }
    // A full keyboard level again, and nothing more for the controller, once it has its last value.
    r.powers = 0; r.steps = 10; r.apply(); r.run(100); CHECK(r.took() == "GSbac5c402 " && !r.powers);
    // From in between to a stop of the same level: the keyboard's level again, then Windows' value for it.
    r.steps = 9; r.apply(); r.run(100); CHECK(r.took().empty() && r.powers == 1);
    r.steps = 10; r.apply(); r.run(1000); CHECK(r.took() == "GSbac5c402 " && r.powers == 2 && r.power == 170);
    r.steps = 9; r.apply(); r.run(100); r.took(); r.powers = 0;
    r.steps = 0; r.apply(); r.run(1000); CHECK(r.took() == "GSbac5c400 " && r.powers == 1 && !r.power);
    // F4 alone never needs the controller.
    r.powers = 0;
    for (int i = 0; i < 8; ++i) { r.light.force(uint8_t(i % 4)); r.run(300); CHECK(r.light.showing() == i % 4); }
    CHECK(!r.powers);
    // Within one level the keyboard hears nothing.
    r.level(899); r.on(1); r.run(100);
    r.took();
    r.powers = 0;
    for (uint32_t v = 900; v < 920; ++v) { r.level(v); r.run(2); }
    CHECK(r.took().empty() && r.power == a14::KeyLight::powerOf(919) && r.powers <= 20);
    // Asleep it is off before dark() says so, and afterwards it is back.
    r.light.sleep(true);
    for (int i = 0; i < 50 && !r.light.dark(); ++i) r.run(1);
    CHECK(r.light.dark() && !r.power);
    r.powers = 0; r.run(200); CHECK(!r.powers);
    r.light.sleep(false); r.run(300);
    CHECK(r.power == a14::KeyLight::powerOf(919));
    // Without an answer of the keyboard the controller still hears it.
    r.answers = false; r.level(100); r.run(2000); CHECK(r.power == a14::KeyLight::powerOf(100));
    r.on(0); r.run(2000); CHECK(!r.power);
}

int main()
{
    exact();
    Rig r;
    // Nothing is sent before somebody chooses, and a sleep has nothing to wait for.
    r.run(100);
    r.light.sleep(true); r.run(5); CHECK(r.light.dark()); r.light.sleep(false); r.run(5);
    CHECK(!r.powers);
    CHECK(r.took().empty());
    r.run(200);
    // The level alone does not switch it on. 
    r.level(a14::KeyLight::valueOf(2)); CHECK(r.last); r.run(5); CHECK(r.took() == "GSbac5c400 ");
    r.on(1); r.run(5); CHECK(r.took() == "GSbac5c402 ");
    r.on(1); r.level(a14::KeyLight::valueOf(2)); r.run(500); CHECK(r.took().empty());
    r.on(0); r.run(5); CHECK(r.took() == "GSbac5c400 ");
    r.on(1); r.run(5); CHECK(r.took() == "GSbac5c402 ");
    // Reports that make no sense change nothing.
    r.level(0); CHECK(!r.last); r.level(a14::KeyLight::kMost + 1); CHECK(!r.last); r.level(0x10001); CHECK(!r.last);
    const uint8_t cut[] = {1, 3, 0}, other[] = {2, 1, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!r.light.set(cut, sizeof cut) && !r.light.set(other, sizeof other) && !r.light.set(cut, 0) && r.light.wanted() == 2);
    // What macOS reads back.
    uint8_t out[9];
    r.level(a14::KeyLight::valueOf(3));
    CHECK(r.light.get(1, out) == 9 && out[0] == 1 && (out[1] | out[2] << 8) == a14::KeyLight::kMost && !out[3] && out[5] == 0xf4 && out[6] == 1);
    CHECK(r.light.get(3, out) == 6 && out[0] == 3 && out[1] == 1);
    CHECK(!r.light.get(5, out));
    r.run(5); CHECK(r.took() == "GSbac5c403 ");
    // Off in a sleep, and back afterwards a little later. A change in the sleep counts after it.
    r.light.sleep(true); CHECK(!r.light.dark()); r.run(5); CHECK(r.light.dark()); CHECK(r.took() == "GSbac5c400 ");
    r.level(a14::KeyLight::valueOf(1)); r.run(300); CHECK(r.took().empty());
    r.light.sleep(false); r.run(90); CHECK(r.took().empty()); r.run(20); CHECK(r.took() == "GSbac5c401 ");
    // A keyboard that doesn't answer is asked five times, and again at the next change.
    r.answers = false; r.level(a14::KeyLight::valueOf(2)); r.run(3000); CHECK(r.took() == "G! G! G! G! G! ");
    r.answers = true; r.run(500); CHECK(r.took().empty());
    r.level(a14::KeyLight::valueOf(3)); r.run(5); CHECK(r.took() == "GSbac5c403 ");

    // Every step of macOS's keys has a value of its own, and every level has steps.
    unsigned count[4] = {};
    for (int step = 0; step <= 16; ++step) {
        Rig f;
        f.steps = step;
        f.apply();
        ++count[f.light.wanted()];
        CHECK(!step == !f.light.wanted());
        CHECK(!step || f.light.value() == 1u + unsigned(step) * a14::KeyLight::kStep);
    }
    CHECK(count[0] == 1 && count[1] >= 5 && count[2] >= 5 && count[3] >= 5);
    for (uint8_t l : {0, 1, 2, 3}) CHECK(a14::KeyLight::levelOf(a14::KeyLight::valueOf(l)) == l);

    // F4 goes through all levels, with macOS's own steps, whether macOS answers fast or slowly.
    for (unsigned late : {1000u, 50000u, 150000u}) {
        Rig f;
        f.lateUs = late;
        f.steps = 16; f.apply(); f.run(10);
        for (int round = 0; round < 3; ++round)
            for (uint8_t want : {0, 1, 2, 3}) {
                f.key.press(f.light);
                f.run(4000);
                if (f.light.wanted() != want || f.light.showing() != want) std::printf("late=%u round=%d steps=%d\n", late, round, f.steps);
                CHECK(f.light.wanted() == want);
                CHECK(f.light.showing() == want);
                CHECK(!f.bits && !f.key.alone);
            }
    }
    // Two quick presses are two levels.
    { Rig f; f.steps = 0; f.on(0); f.key.press(f.light); f.run(10); f.key.press(f.light); f.run(1500); CHECK(f.light.wanted() == 2); }
    // Without macOS, before it has set a level and when it stops answering.
    {
        Rig f;
        f.macos = false;
        for (uint8_t want : {1, 2, 3, 0, 1}) { f.key.press(f.light); f.run(1500); CHECK(f.light.showing() == want); CHECK(!f.bits); }
        CHECK(f.key.alone == 5);
        CHECK(f.presses <= 25);
    }
    if (wrong) return 1;
    std::puts("A14 key light PASS");
}
