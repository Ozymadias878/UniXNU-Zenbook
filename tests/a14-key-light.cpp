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
    void apply() {
        if (!steps) { on(0); return; }
        level(uint32_t(std::lround(1 + steps / 16.0 * (a14::KeyLight::kLevels - 1))));
        on(1);
    }
    void run(unsigned ms) {
        for (const uint64_t end = us + ms * 1000ull; us < end; us += 1000) {
            key.tick(us, light, [&](uint8_t now) {
                if (now) { ++presses; CHECK(!bits); if (macos) way.push_back({us + lateUs, now == 1 ? 1 : -1}); }
                bits = now;
            });
            while (!way.empty() && way.front().first <= us) {
                steps = std::min(16, std::max(0, steps + way.front().second));
                way.erase(way.begin());
                apply();
            }
            light.tick(us, [&](const uint8_t *b, uint32_t n) {
                for (uint32_t i = 0; i < n; ++i) { char t[4]; std::snprintf(t, sizeof t, "%02x", b[i]); sent += t; }
                sent += answers ? " " : "! ";
                return answers;
            });
        }
    }
    std::string took() { std::string s; s.swap(sent); return s; }
};

int main()
{
    Rig r;
    // Nothing is sent before somebody chooses, and a sleep has nothing to wait for.
    r.run(100);
    r.light.sleep(true); r.run(5); CHECK(r.light.dark()); r.light.sleep(false); r.run(5);
    CHECK(r.took().empty());
    r.run(200);
    // The level alone does not switch it on. The first command to the keyboard is the start.
    r.level(2); CHECK(r.last); r.run(5); CHECK(r.took() == "d08f01 bac5c400 ");
    r.on(1); r.run(5); CHECK(r.took() == "bac5c402 ");
    r.on(1); r.level(2); r.run(500); CHECK(r.took().empty());
    r.on(0); r.run(5); CHECK(r.took() == "bac5c400 ");
    r.on(1); r.run(5); CHECK(r.took() == "bac5c402 ");
    // Reports that make no sense change nothing.
    r.level(0); CHECK(!r.last); r.level(4); CHECK(!r.last); r.level(0x101); CHECK(!r.last);
    const uint8_t cut[] = {1, 3, 0}, other[] = {2, 1, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!r.light.set(cut, sizeof cut) && !r.light.set(other, sizeof other) && !r.light.set(cut, 0) && r.light.wanted() == 2);
    // What macOS reads back.
    uint8_t out[9];
    r.level(3);
    CHECK(r.light.get(1, out) == 9 && out[0] == 1 && out[1] == 3 && !out[2] && out[5] == 0xf4 && out[6] == 1);
    CHECK(r.light.get(3, out) == 6 && out[0] == 3 && out[1] == 1);
    CHECK(!r.light.get(5, out));
    r.run(5); CHECK(r.took() == "bac5c403 ");
    // Off in a sleep, and back afterwards with a new start, a little later. A change in the sleep counts after it.
    r.light.sleep(true); CHECK(!r.light.dark()); r.run(5); CHECK(r.light.dark()); CHECK(r.took() == "bac5c400 ");
    r.level(1); r.run(300); CHECK(r.took().empty());
    r.light.sleep(false); r.run(90); CHECK(r.took().empty()); r.run(20); CHECK(r.took() == "d08f01 bac5c401 ");
    // A keyboard that doesn't answer is asked five times, and again at the next change.
    r.answers = false; r.level(2); r.run(3000); CHECK(r.took() == "bac5c402! d08f01! d08f01! d08f01! d08f01! ");
    r.answers = true; r.run(500); CHECK(r.took().empty());
    r.level(3); r.run(5); CHECK(r.took() == "d08f01 bac5c403 ");

    // F4 goes through all levels, with macOS's own steps, whether macOS answers fast or slowly.
    for (unsigned late : {1000u, 50000u, 150000u}) {
        Rig f;
        f.lateUs = late;
        f.steps = 16; f.apply(); f.run(10);
        for (int round = 0; round < 3; ++round)
            for (uint8_t want : {0, 1, 2, 3}) {
                f.key.press(f.light);
                f.run(1500);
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
        CHECK(f.presses <= 80);
    }
    if (wrong) return 1;
    std::puts("A14 key light PASS");
}
