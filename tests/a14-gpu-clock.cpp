// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14GpuClock.h:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-gpu-clock.cpp -o /tmp/a14-gpu-clock && /tmp/a14-gpu-clock
#include "A14GpuClock.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

// The management processor: it reads a question when the bell rings and answers a while later, sometimes with something else before it.
struct Gmu {
    uint32_t words[3072] = {};
    uint32_t level = 0, rings = 0, delay = 3, waits = 0, extra = 0, refuse = 0;
    bool dead = false, pending = false;
    uint32_t header = 0;
    uint32_t read(uint32_t at) const { assert(at % 4 == 0 && at < sizeof(words)); return words[at / 4]; }
    void write(uint32_t at, uint32_t value) { assert(at % 4 == 0 && at < sizeof(words)); words[at / 4] = value; }
    void put(uint32_t a, uint32_t b, uint32_t c) {
        uint32_t &w = words[(72 + 44) / 4];
        for (uint32_t v : {a, b, c, 0xfafafafau}) { words[2048 + w] = v; w = (w + 1) % 1024; }
    }
    void ring() {
        ++rings;
        if (dead) return;
        uint32_t &r = words[(24 + 40) / 4];
        const uint32_t w = words[(24 + 44) / 4];
        assert((r + 4) % 1024 == w);
        header = words[1024 + r];
        assert((header & 0xff) == 30 && (header >> 8 & 0xff) == 4);
        assert(words[1024 + (r + 1) % 1024] == 1 && words[1024 + (r + 2) % 1024] == words[1024 + (r + 3) % 1024]);
        level = words[1024 + (r + 2) % 1024];
        r = w;
        pending = true;
        waits = 0;
    }
    void pause(uint32_t us) {
        assert(us == 100);
        if (!pending || ++waits < delay) return;
        pending = false;
        for (uint32_t i = 0; i < extra; ++i) put(3 << 8 | 126, 0x123u << 20, 0);
        put(3 << 8 | 126, header, refuse);
    }
};

int main()
{
    {
        Gmu gmu;
        a14::GmuMail<Gmu> mail{gmu};
        for (uint32_t i = 0; i < 6000; ++i) {     // round both queues, and round the numbers
            gmu.extra = i % 3;
            gmu.delay = i % 7;
            assert(mail.vote(i % 9) == 0);
            assert(gmu.level == i % 9 && gmu.rings == i + 1);
        }
        gmu.refuse = 5;
        assert(mail.vote(2) == -3);
        gmu.refuse = 0;
        gmu.dead = true;
        assert(mail.vote(3) == -4);
        assert(mail.vote(3) == -1);
    }
    {
        a14::GpuPace pace = {2, 5, 8, 5};
        const auto run = [&](uint32_t percent, uint32_t ms, int temperature = 500) {
            for (uint32_t t = 0; t < ms * 1000;) {
                const uint32_t us = pace.pauseUs();
                pace.next(us * percent / 100, us, temperature);
                t += us;
            }
            return pace.now;
        };
        assert(run(0, 400) == 5 && run(0, 200) == 2);      // idle for half a second
        assert(run(5, 5000) == 2 && run(11, 5000) == 2);   // little work stays there
        assert(run(12, 32) == 5);                          // the first look after more came
        assert(run(7, 5000) == 5 && run(4, 1100) == 2);
        assert(run(20, 5000) == 5);
        assert(run(60, 8) == 8);
        assert(run(25, 5000) == 8);                        // the same work at the higher clock
        assert(run(18, 1100) == 5 && run(25, 5000) == 5);  // easy work goes down again, and stays there
        assert(run(40, 60) == 8 && run(18, 1100) == 5 && run(80, 8) == 8);
        pace.sinceUs = pace.sumUs = 0;
        assert(run(5, 250) == 8 && run(5, 100) == 5 && run(5, 700) == 2 && run(100, 32) == 8);
        assert(run(100, 5000) == 8);
        assert(run(100, 8, 905) == 5 && run(100, 1000, 870) == 5 && run(100, 8, 840) == 8);   // too hot, until it has cooled down
        assert(run(100, 8, a14::GpuPace::kHot) == 5);      // no sensor
        assert(run(100, 8, 985) == 2 && run(100, 1000, 930) == 2 && run(100, 8, 915) == 5);      // much too hot
        run(100, 8, 500);
        assert(run(0, 1100) == 2 && run(80, 32) == 8);
        // Nothing above the usual level.
        pace = {1, 3, 3, 3};
        assert(run(100, 1000) == 3 && run(0, 1100) == 1 && run(1, 32) == 1 && run(20, 32) == 3);
        // Work that comes in bursts, a job of 2 ms every 16: no going up and down.
        pace = {2, 5, 8, 5};
        uint32_t changes = 0;
        for (uint32_t i = 0; i < 1000; ++i) {
            const uint32_t before = pace.now;
            changes += pace.next(i % 2 ? 2000 : 0, 8000, 500) != before;
        }
        printf("light work: %u changes in 8 s\n", changes);
        assert(!changes);
    }
    {
        // A picture of 1.9 ms at 1107 MHz 105 times a second, as in the log of a14-usb-49, which held the top clock for minutes. The same work
        // takes longer at a lower clock.
        a14::GpuPace pace = {2, 5, 8, 8};
        uint32_t left = 0, atTop = 0, changes = 0;
        for (uint32_t t = 0; t < 20000000;) {
            const uint32_t us = pace.pauseUs(), before = pace.now, cost = pace.now == 8 ? 1900 : pace.now == 5 ? 2550 : 3820;
            uint32_t busy = 0;
            for (uint32_t i = 0; i < us; i += 10, t += 10) {
                if (t % 9520 == 0) left += cost;
                if (left >= 10) { left -= 10; busy += 10; }
            }
            changes += pace.next(busy, us, 500) != before;
            if (pace.now == 8) atTop += us;
        }
        printf("105 pictures of 1.9 ms: %u%% at the top clock, %u changes in 20 s\n", atTop / 200000, changes);
        assert(atTop < 2000000 && changes < 10);
    }
    {
        // A blinking cursor: 1.2 ms of work twice a second. Then ten small pictures a second. Both stay at the low clock.
        for (const uint32_t every : {500u, 96u}) {
            a14::GpuPace pace = {2, 5, 8, 5};
            uint32_t low = 0, all = 0, changes = 0, waited = 0;
            while (all < 10000000) {
                const uint32_t us = pace.pauseUs(), before = pace.now;
                waited += us;
                const bool work = waited >= every * 1000;
                if (work) waited = 0;
                changes += pace.next(work ? 1200 : 0, us, 500) != before;
                all += us;
                if (pace.now == 2) low += us;
            }
            printf("a job every %u ms: %u%% at the low clock, %u changes\n", every, unsigned(uint64_t(low) * 100 / all), changes);
            assert(changes == 1 && low > all / 10 * 9);
        }
    }
    // Light use as in the log of a14-usb-54: pictures of 0.8 to 4 ms (at 1107 MHz) in short groups with pauses, about 6 percent of work. Then
    // an animation at 60 Hz that needs 6 ms a picture, and one long load.
    for (const bool careful : {false, true}) {
        a14::GpuPace pace = {2, 5, 8, 5};
        pace.careful = pace.easy = careful;
        uint32_t left = 0, seed = 1, atTop = 0, sum = 0, nextJob = 0, group = 0, longest = 0;
        const auto speed = [&] { return pace.now == 8 ? 1107u : pace.now == 5 ? 825u : 550u; };
        const auto look = [&](uint32_t &t, auto job) {
            const uint32_t us = pace.pauseUs();
            uint32_t busy = 0;
            for (uint32_t i = 0; i < us; i += 10, t += 10) {
                left += job(t);                                         // in us at 1107 MHz, times 1107
                if (left) { busy += 10; left -= left < 10 * speed() ? left : 10 * speed(); }
                longest = left > longest ? left : longest;
            }
            sum += busy;
            if (pace.now == 8) atTop += us;
            pace.next(busy, us, 500);
        };
        for (uint32_t t = 0; t < 60000000;) look(t, [&](uint32_t at) -> uint32_t {
            if (at < nextJob) return 0;
            seed = seed * 1103515245 + 12345;
            const uint32_t dice = seed >> 16 & 0x7fff;
            if (!group) group = 4 + dice % 12;
            nextJob = at + (--group ? 16670 : 150000 + dice % 400 * 1000);
            return (800 + dice % 3200) * 1107;
        });
        printf("light use, careful=%d: %u%% at the top clock, %u%% busy, a picture waits %u us at most\n", careful, atTop / 600000, sum / 600000, longest / 1107);
        assert(careful ? atTop < 60000000 / 20 : atTop > 60000000 / 4);
        assert(longest / 1107 < 8000);
        if (!careful) continue;
        left = atTop = 0;
        uint32_t t = 0;
        while (t < 2000000) look(t, [&](uint32_t at) -> uint32_t { return at % 16670 / 10 ? 0 : 6000 * 1107; });
        printf("an animation of 6 ms a picture: %u%% at the top clock\n", atTop / 20000);
        assert(atTop > 1800000);
        left = 0;
        pace.now = 2;
        pace.easy = true;
        t = 0;
        while (pace.now != 8 && t < 1000000) look(t, [&](uint32_t) -> uint32_t { return 100 * 1107; });
        printf("a load after a pause: top clock after %u us\n", t);
        assert(t <= 32000);
    }
    puts("PASS");
}
