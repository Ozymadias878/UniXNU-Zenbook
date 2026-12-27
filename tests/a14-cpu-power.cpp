// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14CpuPower.h:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-cpu-power.cpp -o /tmp/a14-cpu-power && /tmp/a14-cpu-power
#include "A14CpuPower.h"
#include <cassert>
#include <cstdio>
#include <vector>

// CPUCP: it looks at the page when the bell rings and answers some waits later.
struct Cpucp {
    uint32_t words[128] = {0, 1};
    uint32_t major = 4, delay = 2, waits = 0, rings = 0, level[2] = {99, 99}, clusters = 2;
    bool dead = false, pending = false, numbered = true, fast = true, wide = false, wrongNumber = false, refuses = false;
    uint32_t bad = 0;                                           // a question that it answers with an error
    std::vector<uint32_t> mhz[2] = {{710, 998, 1440, 1996, 2515, 2956, 2976}, {710, 998, 1440, 1996, 2515, 2956, 2956}};

    uint32_t read(uint32_t at) const { assert(at % 4 == 0 && at < sizeof words); return words[at / 4]; }
    void write(uint32_t at, uint32_t value) {
        assert(at % 4 == 0 && at < sizeof words);
        assert(!pending);
        words[at / 4] = value;
    }
    void ring() {
        ++rings;
        assert(words[1] == 0 && words[4] == 0);
        assert((words[6] >> 10 & 0xff) == 0x13 && (words[6] >> 8 & 3) == 0);
        pending = true;
        waits = 0;
    }
    void pause(uint32_t) { if (!dead && pending && ++waits >= delay) answer(); }
    void answer() {
        pending = false;
        const uint32_t what = words[6] & 0xff, a = words[7], b = words[8], sent = (words[5] - 4) / 4;
        std::vector<uint32_t> out;
        int status = what == bad && bad ? -1 : 0;
        if (what == 0) { assert(sent == 0); out = {major << 16}; }
        else if (what == 1) { assert(sent == 0); out = {clusters, 0, 0, 0}; }
        else if (what == 2) { assert(sent == 1); out = {a == 7 && fast ? 1u : 0u}; }
        else if (what == 3) { assert(sent == 1 && a < 2); out = {(refuses ? 0 : 1u << 30) | (numbered ? 1u << 25 : 0) | 1u << 27, 500, 2956000, 2956, 0, 0, 0, 0}; }
        else if (what == 4) {
            assert(sent == 2 && a < 2);
            const auto &all = mhz[a];
            uint32_t here = 0;
            out = {0};
            for (uint32_t i = b; i < all.size() && here < 3; ++i, ++here) {
                out.insert(out.end(), {numbered ? all[i] * 7 : all[i], 10 * i, 30});
                if (major >= 4) out.insert(out.end(), {all[i] * 1000, i});
            }
            out[0] = here | uint32_t(all.size() - b - here) << 16;
        } else if (what == 7) { assert(sent == 2 && a < 2); level[a] = b; }
        else if (what == 11) {
            assert(sent == 2 && b == 7);
            out = {1u | (wide ? 3u : 2u) << 1, 700, 0x17d90000 + 16 * a, 0, 4, 0x17d98000, 0, 1u << a, 0, ~(1u << a), 0};
        } else status = -1;
        if (status) out.clear();
        words[5] = 8 + 4 * uint32_t(out.size());
        words[7] = uint32_t(status);
        for (uint32_t i = 0; i < out.size(); ++i) words[8 + i] = out[i];
        if (wrongNumber) words[6] ^= 1u << 18;
        words[1] = 1;
    }
};

static void questions() {
    {
        Cpucp cp;
        a14::CpuMail<Cpucp> mail{cp};
        a14::CpuSpeeds s;
        assert(learnSpeeds(mail, 0, s) == 0);
        assert(s.count == 7 && s.khz[0] == 710000 && s.khz[6] == 2976000 && s.name[6] == 6 && !s.dropped);
        assert(s.fast == 0x17d90000 && s.bell == 0x17d98000 && s.ringSet == 1 && s.ringKeep == ~1u && s.restUs == 700);
        assert(learnSpeeds(mail, 1, s) == 0);
        assert(s.count == 6 && s.khz[5] == 2956000 && s.name[5] == 6 && s.dropped == 1);     // the later of the two
        assert(s.fast == 0x17d90010);
        assert(s.atLeast(0) == 0 && s.atLeast(710001) == 1 && s.atLeast(9999999) == 5 && s.atMost(1) == 0 && s.atMost(1500000) == 2);
        const uint32_t words[2] = {1, 3};
        assert(mail.post(mail.SetLevel, words, 2));
        assert(!mail.post(mail.SetLevel, words, 2) && cp.rings);     // it has not looked yet
        cp.pause(1); cp.pause(1);
        assert(cp.level[1] == 3 && cp.level[0] == 99 && mail.free());
        for (unsigned i = 0; i < 3000; ++i) { uint32_t out[1]; assert(mail.ask(0, nullptr, 0, out, 1) == 1); }    // the number wraps
    }
    {
        Cpucp cp;                                               // older protocol, plain levels
        cp.major = 3; cp.numbered = false; cp.fast = false;
        a14::CpuMail<Cpucp> mail{cp};
        a14::CpuSpeeds s;
        assert(learnSpeeds(mail, 0, s) == 0);
        assert(s.count == 7 && s.khz[3] == 1996000 && s.name[3] == 1996 && !s.fast && s.restUs == 500);
    }
    const auto result = [](auto change) {
        Cpucp cp;
        change(cp);
        a14::CpuMail<Cpucp> mail{cp};
        a14::CpuSpeeds s;
        const int r = learnSpeeds(mail, 1, s);
        assert(r || !s.fast);
        return r;
    };
    assert(result([](Cpucp &c) { c.dead = true; }) == -101);
    assert(result([](Cpucp &c) { c.words[1] = 0; }) == -100);
    assert(result([](Cpucp &c) { c.wrongNumber = true; }) == -102);
    assert(result([](Cpucp &c) { c.refuses = true; }) == -3001);
    assert(result([](Cpucp &c) { c.clusters = 1; }) == -1000);
    assert(result([](Cpucp &c) { c.bad = 4; }) == -4001);
    assert(result([](Cpucp &c) { c.bad = 11; }) == 0);          // by mail then
    assert(result([](Cpucp &c) { c.wide = true; }) == 0);
    assert(result([](Cpucp &c) { c.mhz[1] = {500}; }) == -4002);
}

// One busy core of four with a pattern of work, looked at every 4 ms. busy(ms, khz): does it work in this millisecond.
struct Run {
    a14::CpuSpeeds speeds;
    a14::CpuPace pace;
    uint64_t us = 1000, rest[4] = {};
    Run() {
        for (uint32_t i = 0; i < 12; ++i) speeds.add(710400 + 211200 * i, i);
        pace.speeds = &speeds;
        pace.looked = us;
    }
    template<class Busy> void go(uint32_t ms, Busy busy) {
        for (uint32_t i = 0; i < ms; ++i) {
            us += 1000;
            for (uint32_t c = 0; c < 4; ++c) if (c || !busy(i)) rest[c] += 1000;
            if (pace.due(us)) pace.now = pace.look(us, rest);
        }
    }
    uint32_t mhz() const { return speeds.khz[pace.now] / 1000; }
};

static void pace() {
    Run r;
    r.go(200, [](uint32_t) { return false; });
    assert(r.mhz() == 710);
    r.go(4, [](uint32_t) { return true; });
    assert(r.mhz() >= 1700 && r.mhz() < 3000);
    r.go(4, [](uint32_t) { return true; });
    assert(r.pace.now == 11);                                   // everything after 8 ms
    r.go(1000, [](uint32_t) { return true; });
    assert(r.pace.now == 11);
    r.go(40, [](uint32_t) { return false; });
    assert(r.pace.now == 11);                                   // still kept
    r.go(120, [](uint32_t) { return false; });
    assert(r.mhz() == 710);
    // 6 ms of work for every picture at 60 Hz: the speed settles and doesn't fall between two pictures.
    r.go(500, [](uint32_t i) { return i % 16 < 6; });
    uint32_t least = 11;
    for (unsigned i = 0; i < 40; ++i) {
        r.go(4, [i](uint32_t ms) { return (4 * i + ms) % 16 < 6; });
        if (r.pace.now < least) least = r.pace.now;
    }
    assert(r.speeds.khz[least] >= 1400000);
    // The limit wins, and goes away again.
    r.pace.limit = 1500000;
    r.go(100, [](uint32_t) { return true; });
    assert(r.mhz() <= 1500 && r.mhz() >= 1300);
    r.pace.limit = 1;
    r.go(8, [](uint32_t) { return true; });
    assert(r.pace.now == 0);
    r.pace.limit = 0;
    r.go(8, [](uint32_t) { return true; });
    assert(r.pace.now == 11);
    // After a short rest as before, after a long one from the middle, and then up or down with the need.
    r.us += 10000;
    for (auto &x : r.rest) x += 10000;
    assert(r.pace.woke(r.us, r.rest) == 11);
    r.us += 5000000;
    for (auto &x : r.rest) x += 5000000;
    r.pace.now = r.pace.woke(r.us, r.rest);
    assert(r.mhz() >= 1400 && r.mhz() < 1800);
    r.go(8, [](uint32_t) { return true; });
    assert(r.pace.now == 11);
    r.us += 5000000;
    for (auto &x : r.rest) x += 5000000;
    r.pace.now = r.pace.woke(r.us, r.rest);
    r.go(100, [](uint32_t i) { return i % 16 == 0; });
    assert(r.mhz() <= 1000);
    // A counter that stands still or goes back is work, not an endless rest.
    r.rest[1] = 0;
    r.go(4, [](uint32_t) { return false; });
}

static void rest() {
    a14::CoreRest r;
    assert(r.deep(~0ull, 600) && !r.deep(599, 600));
    uint64_t t = 1000;
    const auto one = [&](uint64_t time) { r.begin(t); assert(r.soFar(t + time) == r.total + time); t += time; assert(r.end(t, 600) == time); t += 10; };
    one(5000);
    assert(r.total == 5000 && r.since == 0 && r.deep(1000, 600));
    one(100); one(100);
    assert(r.deep(1000, 600));
    one(100);
    assert(!r.deep(1000, 600));                                 // three short ones among the last eight
    for (int i = 0; i < 8; ++i) one(700);
    assert(r.deep(1000, 600));
    assert(r.end(t, 600) == 0);                                 // it did not rest
    r.begin(t);
    assert(r.end(t - 5, 600) == 0);
}

int main() {
    questions();
    pace();
    rest();
    puts("a14-cpu-power: PASS");
}
