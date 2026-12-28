// SPDX-License-Identifier: BSD-2-Clause-Patent
// How fast the cores run and how deep they rest. The clocks belong to a small processor of their own (CPUCP), which takes requests in the
// SCMI performance protocol, as Linux's scmi-cpufreq sends them. Without a request it keeps the cores at their highest clock, also
// while nothing runs. No kernel dependencies: tests/a14-cpu-power.cpp runs all of this against a model on the host.
#pragma once
#include <stdint.h>

namespace a14 {

// A page of memory shared with CPUCP, and its bell. Bus: read(at), write(at, value), ring(), pause(us). `at` counts bytes.
template<class Bus>
struct CpuMail {
    static constexpr uint32_t kStatus = 4, kFlags = 16, kLength = 20, kHeader = 24, kBody = 28, kRoom = 0x200;
    static constexpr uint32_t kPerformance = 0x13, kMostWords = (kRoom - kBody) / 4;
    enum Question : uint32_t { Version = 0, Domains = 1, Message = 2, Domain = 3, Levels = 4, SetLevel = 7, FastWay = 11 };
    Bus &bus;
    uint32_t number = 0;

    bool free() const { return bus.read(kStatus) & 1; }
    // Sends without waiting for the answer. False while the last question still lies there.
    bool post(uint32_t what, const uint32_t *words, uint32_t count) {
        if (!free()) return false;
        number = (number + 1) & 0x3ff;
        bus.write(kStatus, 0);
        bus.write(kFlags, 0);                               // no interrupt for the answer
        bus.write(kLength, 4 + 4 * count);
        bus.write(kHeader, what | kPerformance << 10 | number << 18);
        for (uint32_t i = 0; i < count; ++i) bus.write(kBody + 4 * i, words[i]);
        bus.ring();
        return true;
    }
    // Waits for the answer, at most about 30 ms. How many words came, or below 0: -100 the mailbox is busy, -101 no answer, -102 an answer to
    // something else, or CPUCP's own error.
    int ask(uint32_t what, const uint32_t *words, uint32_t count, uint32_t *out, uint32_t most) {
        if (!post(what, words, count)) return -100;
        for (unsigned tries = 0; !free(); ++tries) {
            if (tries == 600) return -101;
            bus.pause(50);
        }
        if (bus.read(kStatus) & 2 || bus.read(kHeader) >> 18 != number) return -102;
        const uint32_t bytes = bus.read(kLength), status = bus.read(kBody);
        if (bytes < 8 || bytes > kRoom - kHeader) return -102;
        if (status) return int32_t(status) < 0 && int32_t(status) > -100 ? int32_t(status) : -102;
        uint32_t got = (bytes - 8) / 4;
        if (got > most) got = most;
        for (uint32_t i = 0; i < got; ++i) out[i] = bus.read(kBody + 4 + 4 * i);
        return int(got);
    }
};

// What CPUCP says about one cluster.
struct CpuSpeeds {
    static constexpr uint32_t kMost = 32;
    uint32_t count = 0, khz[kMost] = {}, name[kMost] = {};      // from slow to fast; name: what CPUCP calls the speed
    uint32_t restUs = 0;                                        // it wants no more than one request in this time
    uint64_t fast = 0, bell = 0;                                // a word that takes a request without the mailbox, 0 without one
    uint32_t ringSet = 0, ringKeep = 0;
    uint32_t flags = 0, dropped = 0;

    // Speeds come in order. CPUCP names one twice; the later one counts.
    void add(uint32_t speed, uint32_t what) {
        if (!speed || (count && speed < khz[count - 1])) { ++dropped; return; }
        if (count && speed == khz[count - 1]) { name[count - 1] = what; ++dropped; return; }
        if (count == kMost) { ++dropped; return; }
        khz[count] = speed;
        name[count++] = what;
    }
    uint32_t atLeast(uint32_t speed) const {
        for (uint32_t i = 0; i < count; ++i) if (khz[i] >= speed) return i;
        return count ? count - 1 : 0;
    }
    uint32_t atMost(uint32_t speed) const {
        uint32_t i = count ? count - 1 : 0;
        while (i && khz[i] > speed) --i;
        return i;
    }
};

// Asks for everything about a cluster. 0, or what went wrong: the question that failed in the hundreds, and its answer.
template<class Bus>
int learnSpeeds(CpuMail<Bus> &mail, uint32_t cluster, CpuSpeeds &to) {
    using Mail = CpuMail<Bus>;
    uint32_t in[2] = {}, out[Mail::kMostWords] = {};
    to = {};
    int got = mail.ask(Mail::Version, nullptr, 0, out, 1);
    if (got < 1) return got < 0 ? got : -1;
    const uint32_t major = out[0] >> 16;
    got = mail.ask(Mail::Domains, nullptr, 0, out, 4);
    if (got < 1 || (out[0] & 0xffff) <= cluster) return got < 0 ? got - 1000 : -1000;
    in[0] = cluster;
    got = mail.ask(Mail::Domain, in, 1, out, 8);
    if (got < 4) return got < 0 ? got - 3000 : -3000;
    to.flags = out[0];
    to.restUs = out[1] & 0xfffff;
    const uint32_t steadyKhz = out[2], steadyLevel = out[3];
    const bool numbered = major >= 4 && out[0] & 1u << 25;
    if (!(out[0] & 1u << 30)) return -3001;                      // it takes no requests
    const uint32_t each = major >= 4 ? 5 : 3;
    for (uint32_t next = 0, rounds = 0; rounds < 32; ++rounds) {
        in[1] = next;
        got = mail.ask(Mail::Levels, in, 2, out, Mail::kMostWords);
        if (got < 1) return got < 0 ? got - 4000 : -4000;
        const uint32_t here = out[0] & 0xffff, left = out[0] >> 16;
        if (uint32_t(got) < 1 + each * here) return -4001;
        for (uint32_t i = 0; i < here; ++i) {
            const uint32_t *level = out + 1 + each * i;
            const uint64_t speed = numbered ? level[3] : steadyKhz && steadyLevel ? uint64_t(level[0]) * steadyKhz / steadyLevel : level[0];
            to.add(speed < 10000000 ? uint32_t(speed) : 0, numbered ? level[4] : level[0]);
        }
        next += here;
        if (!left || !here) break;
    }
    if (to.count < 2 || to.khz[to.count - 1] < 1000000) return -4002;
    // Is there a word that takes a request directly?
    in[0] = Mail::SetLevel;
    got = mail.ask(Mail::Message, in, 1, out, 1);
    if (got < 1 || !(out[0] & 1)) return 0;
    in[0] = cluster;
    in[1] = Mail::SetLevel;
    got = mail.ask(Mail::FastWay, in, 2, out, 11);
    if (got < 5 || out[4] != 4) return 0;
    // Only a bell of 32 bits is known here. Anything else goes by mail.
    if (out[0] & 1 && (got < 11 || (out[0] >> 1 & 3) != 2)) return 0;
    to.fast = uint64_t(out[3]) << 32 | out[2];
    if ((out[1] & 0xfffff) > to.restUs) to.restUs = out[1] & 0xfffff;
    if (out[0] & 1) {
        to.bell = uint64_t(out[6]) << 32 | out[5];
        to.ringSet = out[7];
        to.ringKeep = out[9];
    }
    return 0;
}

// One core's time without work. It writes this itself, with interrupts off; the others read it.
struct CoreRest {
    volatile uint64_t since = 0, total = 0;                     // since: when the rest that goes on now began, 0 while it works
    volatile uint64_t until = 0;                                // when the last rest ended: it has worked without a pause from there on
    uint32_t shorts = 0;                                        // of the last 8 rests, one bit each: too short to be worth a deep one

    void begin(uint64_t now) { __atomic_store_n(&since, now, __ATOMIC_RELEASE); }
    // How long the rest was.
    uint64_t end(uint64_t now, uint64_t worthIt) {
        const uint64_t from = since;
        if (!from) return 0;
        const uint64_t time = now > from ? now - from : 0;
        __atomic_store_n(&total, total + time, __ATOMIC_RELEASE);
        __atomic_store_n(&until, now, __ATOMIC_RELEASE);
        __atomic_store_n(&since, uint64_t(0), __ATOMIC_RELEASE);
        shorts = (shorts << 1 | (time < worthIt)) & 0xff;
        return time;
    }
    bool deep(uint64_t untilTimer, uint64_t worthIt) const {
        return untilTimer >= worthIt && __builtin_popcount(shorts) < 3;
    }
    uint64_t soFar(uint64_t now) const {
        const uint64_t done = __atomic_load_n(&total, __ATOMIC_ACQUIRE), from = __atomic_load_n(&since, __ATOMIC_ACQUIRE);
        return done + (from && now > from ? now - from : 0);
    }
};

// Which speed a cluster needs. Up at once: a core that was busy the whole time since the last look gets most of the way, and everything at
// the look after that. Down slowly, so that work that comes back with every picture keeps its speed between the pictures.
// The looks come with interrupts, and a core that computes gets none for up to 10 ms. soonUs says when it needs one of its own.
// For how long nobody worked in a group of cores. Threads that hand work to each other on several cores each rest half of the time, but
// together they never do, and a lower speed makes them slower. A pause below kPassUs is such a handover on its way and no rest.
struct GroupRest {
    static constexpr uint32_t kPassUs = 50;
    uint64_t state = 0;                                         // when it changed last << 8 | how many rest
    uint64_t total = 0;                                         // counter ticks without work

    // True when everybody rests now.
    bool begin(uint64_t now, uint32_t of) {
        uint64_t old = __atomic_load_n(&state, __ATOMIC_RELAXED), next;
        do next = now << 8 | ((old + 1) & 0xff);
        while (!__atomic_compare_exchange_n(&state, &old, next, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
        return (next & 0xff) == of;
    }
    // True when everybody rested until now.
    bool end(uint64_t now, uint32_t of, uint64_t pass) {
        uint64_t old = __atomic_load_n(&state, __ATOMIC_RELAXED), next;
        do next = now << 8 | ((old - 1) & 0xff);
        while (!__atomic_compare_exchange_n(&state, &old, next, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
        if ((old & 0xff) != of) return false;
        const uint64_t from = old >> 8;
        if (now > from && now - from >= pass) __atomic_fetch_add(&total, now - from, __ATOMIC_RELAXED);
        return true;
    }
};

struct CpuPace {
    static constexpr uint32_t kLookUs = 4000, kHoldUs = 50000, kFallUs = 10000, kFull = 90, kWakeKhz = 1400000;
    // On battery the last quarter of the clock, which takes the highest voltages, is for work that lasts: a core busy without a pause for this long.
    static constexpr uint32_t kSaverPercent = 76, kLastsUs = 12000;
    static constexpr uint32_t kQuickUs = 500, kLowUs = 2000, kShortUs = 8000, kShortHoldUs = 20000;
    // A core that has worked this long without a pause wants more than a speed below 60 percent. Its cluster's average doesn't show that while
    // other cores do a little now and then. Not on battery, where little pieces of work stay at the low speeds.
    static constexpr uint32_t kRunUs = 300;
    static constexpr uint32_t kShare = 25;                      // percent of the time in which a cluster takes part in a handover to the other
    bool early = false;                                         // looks of its own, and sooner while it may be too slow
    const CpuSpeeds *speeds = nullptr;
    uint64_t looked = 0, keptAt = 0;                            // microseconds
    uint64_t rested[4] = {};
    uint64_t quieted[2] = {};
    uint32_t held = 0, full = 0, now = 0;                       // held: kHz to keep; now: which speed was asked for last
    uint32_t limit = 0;                                         // kHz, 0 is none
    bool saver = false;
    uint32_t fullUs = 0;                                        // how long a core has been busy without a pause
    uint32_t lookUs = kLookUs, leastUs = 0;                     // least: CPUCP wants no more than one request in this time
    uint32_t holdUs = kHoldUs;
    uint64_t wokeAt = 0;                                        // when work came after a long rest
    bool quick = false;                                         // it has just begun to work, or was busy the whole time

    uint32_t most() const { return !limit ? speeds->count - 1 : speeds->atMost(limit); }
    uint32_t pauseUs() const {
        if (!early) return lookUs;
        const uint32_t pause = quick ? kQuickUs : low() ? kLowUs : lookUs;
        return pause < leastUs ? leastUs : pause;
    }
    bool low() const { return speeds->khz[now] < speeds->khz[speeds->count - 1] / 5 * 3; }
    // run: for how long the core that asks has worked without a pause.
    bool runs() const { return early && !saver && speeds && speeds->count && now < most() && low(); }
    bool due(uint64_t us, uint64_t run = 0) const {
        const uint64_t past = us - looked;
        return past >= (speeds && speeds->count ? pauseUs() : lookUs) || (run >= kRunUs && past >= leastUs && runs());
    }
    // How long until a working core should be looked at, 0 when it has the highest speed already.
    uint32_t soonUs(uint64_t us, uint64_t run = kRunUs) const {
        if (!early || !speeds || !speeds->count || now >= most()) return 0;
        const uint64_t past = us - looked, pause = pauseUs();
        uint64_t left = pause > past ? pause - past : 0;
        if (runs() && run < kRunUs && past + (kRunUs - run) >= leastUs && kRunUs - run < left) left = kRunUs - run;
        return left > 100 ? uint32_t(left) : 100;
    }
    // Percent of `time` in which somebody worked: [0] in this cluster, [1] in all.
    uint32_t together(uint32_t which, uint64_t time, const uint64_t quiet[2]) {
        const uint64_t idle = quiet[which] > quieted[which] ? quiet[which] - quieted[which] : 0;
        quieted[which] = quiet[which];
        return idle >= time ? 0 : uint32_t((time - idle) * 100 / time);
    }
    // rest: what each core has rested in all, in microseconds; quiet: for how long this cluster, and all, had nobody at work (GroupRest).
    // Answers the speed to ask for.
    uint32_t look(uint64_t us, const uint64_t rest[4], uint64_t run = 0, const uint64_t *quiet = nullptr) {
        const uint64_t time = us - looked;
        if (time >= 2 * kHoldUs) return speeds && speeds->count ? woke(us, rest, quiet) : 0;   // nearly all of that was rest
        looked = us;
        uint32_t most = 0;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint64_t idle = rest[i] > rested[i] ? rest[i] - rested[i] : 0;
            rested[i] = rest[i];
            const uint32_t busy = idle >= time ? 0 : uint32_t((time - idle) * 100 / time);
            if (busy > most) most = busy;
        }
        uint32_t shared = 0;
        if (quiet && time) {
            const uint32_t here = together(0, time, quiet), all = together(1, time, quiet);
            shared = here >= kShare && all > here ? all : here;
        }
        if (!speeds || !speeds->count) return 0;
        const bool runner = run >= kRunUs && runs();
        if (runner) most = 100;
        const uint32_t top = speeds->khz[speeds->count - 1];
        uint32_t want = uint32_t(uint64_t(speeds->khz[now]) * most / 80);   // a quarter more than what was used
        // Work that goes from core to core keeps its speed, and gets more when it leaves no pause.
        const uint32_t keep = uint32_t(uint64_t(speeds->khz[now]) * shared / 100);
        if (want < keep) want = keep;
        fullUs = most >= kFull ? fullUs + uint32_t(time) : 0;
        if (shared > most) most = shared;
        full = most >= kFull ? full + 1 : 0;
        quick = full == 1;
        if (full >= 2) want = top;
        else if (full && want < top / 5 * 3) want = top / 5 * 3;
        if (want > top) want = top;
        if (saver && fullUs < kLastsUs && want > top / 100 * kSaverPercent) want = top / 100 * kSaverPercent;
        if (want >= held) {
            held = want;
            keptAt = us;
            // One short piece of work does not keep the speed for long. With the next one, a picture later, it does.
            holdUs = early && (us - wokeAt < kShortUs || (runner && run < kShortUs)) ? kShortHoldUs : kHoldUs;
        } else if (us - keptAt >= holdUs) {
            const uint32_t lower = held / 4 * 3;
            held = want > lower ? want : lower;
            keptAt = us - (holdUs - kFallUs);
        }
        return pick();
    }
    // The first core of a cluster works again after all four had rested. After a short rest it goes on as before, after a long one it starts
    // in the middle: from there on the voltage rises with the speed, and a page to draw doesn't wait for the slowest one.
    uint32_t woke(uint64_t us, const uint64_t rest[4], const uint64_t *quiet = nullptr) {
        looked = us;                                            // what it does from now on counts
        for (uint32_t i = 0; i < 4; ++i) rested[i] = rest[i];
        for (uint32_t i = 0; quiet && i < 2; ++i) quieted[i] = quiet[i];
        if (us - keptAt >= holdUs) {
            held = kWakeKhz;
            holdUs = kHoldUs;
            keptAt = us - (kHoldUs - 2 * kFallUs);          // unless it is needed longer
            wokeAt = us;
        }
        full = fullUs = 0;
        quick = true;
        return pick();
    }
    uint32_t pick() const {
        uint32_t level = speeds->atLeast(held);
        if (limit) {
            const uint32_t highest = speeds->atMost(limit);
            if (level > highest) level = highest;
        }
        return level;
    }
};
}  // namespace a14
