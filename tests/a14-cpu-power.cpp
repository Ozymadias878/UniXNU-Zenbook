// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14CpuPower.h:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-cpu-power.cpp -o /tmp/a14-cpu-power && /tmp/a14-cpu-power
#include "A14CpuPower.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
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

// The start of work after a pause, as the kernel sees it: no interrupt comes while a core computes, except the looks that soonUs asks for.
// Answers how much of the highest speed there was in the first `ms`, in percent. slow: the others of the cluster are not all resting.
static uint32_t burst(bool early, uint32_t ms, bool others, uint32_t *looks = nullptr, bool runs = true, bool battery = false) {
    Run r;
    r.pace.saver = battery;
    r.pace.early = early;
    r.go(400, [](uint32_t) { return false; });
    uint64_t done = 0;
    if (!others) {
        r.us += 200000;
        for (auto &x : r.rest) x += 200000;
        r.pace.now = r.pace.woke(r.us, r.rest);
    }
    const uint64_t from = r.us;
    const auto run = [&] { return runs ? r.us - from : 0; };
    uint64_t at = r.us + (runs ? r.pace.soonUs(r.us, 0) : r.pace.soonUs(r.us));
    const uint32_t top = r.speeds.khz[11];
    for (uint32_t i = 0; i < ms * 10; ++i) {
        r.us += 100;
        for (uint32_t c = 1; c < 4; ++c) r.rest[c] += 100;
        done += r.speeds.khz[r.pace.now];
        if (r.pace.early && at && r.us >= at) {
            if (looks) ++*looks;
            if (r.pace.due(r.us, run())) r.pace.now = r.pace.look(r.us, r.rest, run());
            const uint32_t next = runs ? r.pace.soonUs(r.us, run()) : r.pace.soonUs(r.us);
            at = next ? r.us + next : 0;
        }
    }
    return uint32_t(done * 100 / (uint64_t(top) * ms * 10));
}

static void bursts() {
    uint32_t looks = 0;
    const uint32_t before = burst(false, 10, false), now = burst(true, 10, false, &looks), others = burst(true, 10, true);
    const uint32_t averaged = burst(true, 10, true, nullptr, false), battery = burst(true, 10, true, nullptr, true, true);
    printf("first 10 ms after a pause: %u%% of the highest speed without early looks, %u%% with them (%u looks), %u%% beside another core, "
           "%u%% there from the cluster's average alone, %u%% there on battery\n", before, now, looks, others, averaged, battery);
    assert(before < 60 && now >= 93 && looks <= 3 && others >= 93 && averaged < 85 && battery < 85);
    // Pieces of work shorter than kRunUs beside another core leave the speed low, and one of 1 ms keeps it up for 20 ms only.
    Run q;
    q.pace.early = true;
    q.go(400, [](uint32_t) { return false; });
    const auto piece = [&](uint64_t work, uint64_t pause) {
        for (uint64_t run = 0; run < work; run += 100) {
            q.us += 100;
            for (uint32_t c = 1; c < 4; ++c) q.rest[c] += 100;
            if (q.pace.due(q.us, run + 100)) q.pace.now = q.pace.look(q.us, q.rest, run + 100);
        }
        q.us += pause;
        for (auto &x : q.rest) x += pause;
        if (q.pace.due(q.us, 0)) q.pace.now = q.pace.look(q.us, q.rest, 0);
    };
    for (unsigned i = 0; i < 500; ++i) { piece(200, 1800); assert(q.pace.now == 0); }
    piece(1000, 3000);
    assert(q.pace.now == 11);
    for (unsigned i = 0; i < 25; ++i) piece(100, 3900);
    assert(q.mhz() < 1000);
    // Small work after each long rest stays at the speed it starts with, and one long piece does not keep the highest one.
    Run r;
    r.pace.early = true;
    for (unsigned i = 0; i < 20; ++i) {
        r.us += 100000;
        for (auto &x : r.rest) x += 100000;
        r.pace.now = r.pace.woke(r.us, r.rest);
        assert(r.mhz() < 1800 && r.pace.soonUs(r.us) == 500);
        r.us += 300;                                            // and then all rest again
    }
    r.us += 1000; r.pace.now = r.pace.look(r.us, r.rest);
    r.us += 500; r.pace.now = r.pace.look(r.us, r.rest);
    assert(r.pace.now == 11 && r.pace.soonUs(r.us) == 0);
    r.us += 25000;
    for (auto &x : r.rest) x += 25000;
    assert(r.speeds.khz[r.pace.woke(r.us, r.rest)] < 1800000);
    // Pictures at 60 Hz with 6 ms of work each: from the second on the speed waits for the next one.
    Run p;
    p.pace.early = true;
    for (unsigned i = 0; i < 20; ++i) {
        p.pace.now = p.pace.woke(p.us, p.rest);
        assert(i < 2 || p.pace.now == 11);
        for (unsigned k = 0; k < 12; ++k) {
            p.us += 500;
            for (uint32_t c = 1; c < 4; ++c) p.rest[c] += 500;
            if (p.pace.due(p.us)) p.pace.now = p.pace.look(p.us, p.rest);
        }
        p.us += 10700;
        for (auto &x : p.rest) x += 10700;
    }
    // The heat limit ends the looks where it ends the speed, and CPUCP's pause counts.
    p.pace.limit = 1500000;
    p.pace.now = p.pace.pick();
    assert(p.mhz() <= 1500 && !p.pace.soonUs(p.us));
    p.pace.limit = 0; p.pace.leastUs = 3000; p.pace.quick = true; p.pace.looked = p.us;
    assert(p.pace.soonUs(p.us) == 3000);
}

// Two threads that hand a piece of work to each other, each on its own core, as an app and WindowServer do. `across`: in different clusters.
// Every piece takes 2 us at the highest speed and 1 us to arrive. Answers the clock of cluster 0 after 300 ms, in MHz.
static uint32_t handovers(bool shared, bool across, bool battery, uint32_t pauseUs = 0) {
    Run r[2];
    a14::CoreRest core[8];
    a14::GroupRest group[2], everybody;
    uint64_t t = 1000 * 24, next[2] = {0, 0};
    const auto begin = [&](uint32_t i) { if (group[i / 4].begin(t, 4)) (void)everybody.begin(t, 2); core[i].begin(t); };
    const auto end = [&](uint32_t i) { if (group[i / 4].end(t, 4, 50 * 24)) (void)everybody.end(t, 2, 50 * 24); (void)core[i].end(t, 600 * 24); };
    for (uint32_t i = 0; i < 8; ++i) begin(i);
    for (auto &x : r) { x.pace.early = true; x.pace.saver = battery; x.pace.now = 11; x.pace.held = x.speeds.khz[11]; }
    for (uint32_t n = 0; t < 301000 * 24; ++n) {
        const uint32_t i = n & 1 ? (across ? 4 : 1) : 0, c = i / 4;
        end(i);
        t += uint64_t(2 * 24) * r[c].speeds.khz[11] / r[c].speeds.khz[r[c].pace.now];
        const uint64_t us = t / 24;
        if (us >= next[c]) {
            uint64_t rest[4], quiet[2] = {group[c].total / 24, everybody.total / 24};
            for (uint32_t k = 0; k < 4; ++k) rest[k] = core[4 * c + k].soFar(t) / 24;
            if (r[c].pace.due(us)) r[c].pace.now = r[c].pace.look(us, rest, 0, shared ? quiet : nullptr);
            next[c] = us + 500;
        }
        begin(i);
        t += 24 + (n % 100 == 99 ? pauseUs * 24 : 0);
    }
    return r[0].mhz();
}
static void chains() {
    const uint32_t before = handovers(false, false, false), same = handovers(true, false, false), across = handovers(true, true, false);
    const uint32_t battery = handovers(true, false, true), rare = handovers(true, false, false, 5000);
    printf("work that goes from core to core: %u MHz from each core alone, %u together, %u between clusters, %u on battery, %u when it is rare\n",
           before, same, across, battery, rare);
    assert(before == 710 && same >= 3000 && across >= 3000 && battery >= 2000 && battery < 2600 && rare <= 1000);
    // The order in which two cores say that they begin and end doesn't matter.
    a14::GroupRest g;
    (void)g.end(100, 2, 0);
    assert(!g.begin(100, 2) && (g.state & 0xff) == 0);
    assert(!g.begin(200, 2) && g.begin(300, 2) && g.end(1000, 2, 700) && g.total == 700);
    assert(g.begin(2000, 2) && g.end(2600, 2, 700) && g.total == 700);
    // Eight cores at once: nobody gets lost, and the time without work is never more than there was.
    a14::GroupRest group[2], everybody;
    std::vector<std::thread> cores;
    std::atomic<uint64_t> clock{1};
    for (uint32_t i = 0; i < 8; ++i) cores.emplace_back([&, i] {
        for (uint32_t n = 0; n < 200000; ++n) {
            if (group[i / 4].begin(++clock, 4)) (void)everybody.begin(++clock, 2);
            if (group[i / 4].end(++clock, 4, 0)) (void)everybody.end(++clock, 2, 0);
        }
    });
    for (auto &x : cores) x.join();
    assert(!(group[0].state & 0xff) && !(group[1].state & 0xff) && !(everybody.state & 0xff));
    assert(group[0].total <= clock && group[1].total <= clock && everybody.total <= clock);
}

// On battery: the highest speeds only for work without a pause.
static void saver() {
    Run r;
    r.pace.early = r.pace.saver = true;
    const uint32_t cap = r.speeds.khz[r.speeds.atLeast(r.speeds.khz[11] / 100 * 76)] / 1000;
    assert(cap < 2600);
    for (int i = 0; i < 100; ++i) {                             // 8 ms of work for every picture
        r.go(16, [](uint32_t ms) { return ms < 8; });
        assert(r.mhz() <= cap);
    }
    uint32_t ms = 0;
    for (; r.pace.now != 11 && ms < 100; ++ms) r.go(1, [](uint32_t) { return true; });
    assert(ms >= 8 && ms <= 24);
    r.go(500, [](uint32_t) { return true; });
    assert(r.pace.now == 11);
    r.go(200, [](uint32_t) { return false; });
    r.pace.saver = false;                                       // the charger is in: as before
    for (ms = 0; r.pace.now != 11 && ms < 100; ++ms) r.go(1, [](uint32_t) { return true; });
    assert(ms <= 8);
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
    bursts();
    chains();
    saver();
    rest();
    puts("a14-cpu-power: PASS");
}
