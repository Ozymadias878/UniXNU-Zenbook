// SPDX-License-Identifier: BSD-2-Clause-Patent
// Saves power in the processor: the two clusters slow down when there is little to do, resting cores go to the deeper of the two rests that
// Linux uses on this chip (PSCI CPU_SUSPEND 4, "ret": the core keeps its state and comes back like from WFI), and a sleeping laptop waits at
// the lowest speed. The decisions are in A14CpuPower.h; ArmCpu calls this around every rest and after every interrupt
// (patches/armcpu/a14-cpu-power.patch).
// Everything starts 75 s after the display, so that the start of macOS keeps the full speed.
// Boot argument a14-cpu-power=N, a sum: 1 speeds, 2 deep rest, 4 the sleeping laptop, 8 looks of its own at a core that works
// (a timer interrupt after 0.5 to 4 ms, a14-cpu-look.patch), 16 the last core of a sleeping laptop rests with its whole cluster (hamoa.dtsi:
// cluster_cl5), 32 on battery the highest speeds only for work that lasts, 64 emulator (speeds that go nowhere). Without it 63.
// 16 has not run on the laptop, so it also waits for 8 in kern.a14_rest (A14Rest.h).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "A14CpuPower.h"
#include "A14Rest.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

extern "C" {
struct armcpu_power_board {                                     // ArmCpu.cpp with a14-cpu-power.patch
    void (*idle)(uint32_t cpu, int enter);                      // around a rest, with interrupts off
    void (*work)(uint32_t cpu);                                 // after an interrupt, with interrupts off
    int (*rest)(void);                                          // instead of WFI while the system sleeps; 0 when it did nothing
    uint64_t (*soon)(uint32_t cpu);                             // counter ticks until work() is wanted, 0 for no hurry; interrupts off
};
void armcpu_power_register(const struct armcpu_power_board *);
int64_t armcpu_power_features(void);
int64_t armcpu_rest(uint32_t state);
bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
uint32_t armcpu_wake_counts(uint32_t cpu, uint32_t out[4]);     // ArmCpu.cpp with a14-cpu-counts.patch: rests under 100 us
uint64_t armcpu_early_looks(void);                              // ArmCpu.cpp with a14-cpu-look.patch
bool armcpu_line_count(uint32_t slot, uint32_t *line, uint64_t *count);
extern volatile uint32_t a14_usb_looks;                         // A14Ports.cpp
int a14_drive_mark(uint32_t at, int value);                     // YogaUsbTransport.cpp
extern volatile uint32_t a14_rest_ways;                         // A14Sleep.cpp
void a14_cpu_limit_khz(uint32_t cluster, uint32_t khz);
void a14_cpu_power_sleep(bool sleeping);
void a14_cpu_on_battery(bool yes);
void a14_power_asleep(bool asleep);
void a14_gpu_asleep(uint32_t level);                            // YogaAdrenoRuntime.cpp: its clock level for a sleep, 0 awake
}

namespace {
constexpr uint32_t kClusters = 2, kCores = 8;
constexpr uint32_t kSpeeds = 1, kDeep = 2, kSleep = 4, kEarly = 8, kCluster = 16, kSaver = 32, kFake = 64;
constexpr uint32_t kMarks[2] = {30, 31};                        // in the header of a14-adsp.bin (A14Adsp.h): speeds, deep rest
constexpr int kTry = 9;                                         // a mark is kTry << 2 | starts that did not come back
constexpr uint32_t kClusterState = 0x01000054, kDeepState = 4, kDeepWorthUs = 600, kLowerWorthUs = 2000;     // hamoa.dtsi: cluster_c4

struct Page {
    volatile uint32_t *at = nullptr;
    uint32_t bytes = 0;
    A14_RARE bool open(uint64_t physical, uint32_t size) {
        IODeviceMemory *memory = IODeviceMemory::withRange(physical & ~4095ull, 4096);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        if (!map) return false;
        auto *there = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + (physical & 4095));
        uint32_t value = 0;
        uint64_t esr = 0;
        if (!yoga_safe_mmio_rd32(there, &value, &esr)) return false;
        at = there;
        bytes = size;
        return true;
    }
};
struct MailBus {
    Page letters, bell;
    uint32_t read(uint32_t offset) const { return letters.at[offset / 4]; }
    void write(uint32_t offset, uint32_t value) const { letters.at[offset / 4] = value; }
    void ring() const {
        __asm__ volatile("dsb sy" ::: "memory");
        bell.at[1] = 1;                                         // channel 0, the upper half of its word (qcom-cpucp-mbox.c)
    }
    void pause(uint32_t us) const { IODelay(us); }
};

struct Cluster {
    a14::CpuSpeeds speeds;
    a14::CpuPace pace;
    Page fast, bell;
    uint64_t asked = 0, changed = 0;                            // microseconds: the last request, and since when the speed is counted
    uint64_t spent[a14::CpuSpeeds::kMost] = {};                 // microseconds at each speed
    uint32_t changes = 0, refused = 0, lowerings = 0, actual = 0;
    uint32_t taken = 0, lowered = 0;
    bool on = false;

    bool lock() { return !__atomic_exchange_n(&taken, 1u, __ATOMIC_ACQUIRE); }
    void unlock() { __atomic_store_n(&taken, 0u, __ATOMIC_RELEASE); }
} clusters[kClusters];
struct alignas(128) Core {
    a14::CoreRest rest;
    uint32_t rests = 0, deeps = 0;
    uint64_t deepUs = 0;
} cores[kCores];
struct alignas(128) Group { a14::GroupRest rest; } groups[kClusters], everybody;
MailBus bus;
a14::CpuMail<MailBus> mail{bus};
uint32_t mailTaken;
uint32_t ways;                                                  // what is on now
uint32_t deepRefused;
int64_t deepAnswer;
uint64_t hz;
volatile uint32_t nowhere;

uint64_t ticks() {
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
    return value;
}
uint64_t micros(uint64_t value) { return value / hz * 1000000 + value % hz * 1000000 / hz; }

// With the cluster's lock and interrupts off.
bool ask(uint32_t c, uint32_t level, uint64_t us) {
    Cluster &k = clusters[c];
    if (k.fast.at) {
        *k.fast.at = k.speeds.name[level];
        if (k.bell.at) {
            __asm__ volatile("dsb sy" ::: "memory");
            *k.bell.at = (*k.bell.at & k.speeds.ringKeep) | k.speeds.ringSet;
        }
    } else {
        const uint32_t words[2] = {c, k.speeds.name[level]};
        if (__atomic_exchange_n(&mailTaken, 1u, __ATOMIC_ACQUIRE)) return false;
        const bool sent = mail.post(mail.SetLevel, words, 2);
        __atomic_store_n(&mailTaken, 0u, __ATOMIC_RELEASE);
        if (!sent) { ++k.refused; return false; }
    }
    k.spent[k.actual] += us - k.changed;
    k.changed = k.asked = us;
    k.actual = level;
    ++k.changes;
    return true;
}
void rests(uint32_t c, uint64_t t, uint64_t out[4]) {
    for (uint32_t i = 0; i < 4; ++i) out[i] = micros(cores[4 * c + i].rest.soFar(t));
}
void quiets(uint32_t c, uint64_t out[2]) {
    out[0] = micros(__atomic_load_n(&groups[c].rest.total, __ATOMIC_RELAXED));
    out[1] = micros(__atomic_load_n(&everybody.rest.total, __ATOMIC_RELAXED));
}
bool allRest(uint32_t c) {
    for (uint32_t i = 0; i < 4; ++i) if (!__atomic_load_n(&cores[4 * c + i].rest.since, __ATOMIC_SEQ_CST)) return false;
    return true;
}

// For how many microseconds this core has worked without a pause.
uint64_t runs(uint32_t cpu, uint64_t t) {
    const uint64_t from = cores[cpu].rest.until;
    return from && t > from && !cores[cpu].rest.since ? micros(t - from) : 0;
}

void work(uint32_t cpu) {
    if (!(ways & kSpeeds) || cpu >= kCores) return;
    const uint32_t c = cpu / 4;
    Cluster &k = clusters[c];
    const uint64_t t = ticks(), us = micros(t);
    const uint64_t run = runs(cpu, t);
    if (!k.on || !k.pace.due(us, run) || !k.lock()) return;
    if (k.pace.due(us, run)) {
        uint64_t rest[4], quiet[2];
        rests(c, t, rest);
        quiets(c, quiet);
        const uint32_t level = k.pace.look(us, rest, run, quiet);
        if (level == k.actual || ask(c, level, us)) k.pace.now = level;
    }
    k.unlock();
}

void enter(uint32_t cpu) {
    Core &core = cores[cpu];
    const uint32_t c = cpu / 4;
    Cluster &k = clusters[c];
    const uint64_t t = ticks();
    if (!core.rest.since && groups[c].rest.begin(t, 4)) (void)everybody.rest.begin(t, kClusters);
    core.rest.begin(t);
    ++core.rests;
    uint64_t control, at;
    __asm__ volatile("mrs %0, cntv_ctl_el0\n\tmrs %1, cntv_cval_el0" : "=r"(control), "=r"(at));
    const uint64_t until = (control & 3) != 1 ? ~0ull : at > t ? at - t : 0;
    if (!core.rest.deep(until, kDeepWorthUs * hz / 1000000)) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    // The last core of a cluster turns the speed down. It stays that way until one of them works again.
    if (ways & kSpeeds && k.on && k.actual && until >= kLowerWorthUs * hz / 1000000 && allRest(c)) {
        const uint64_t us = micros(t);
        if (us - k.asked >= (k.speeds.restUs > 1000 ? k.speeds.restUs : 1000) && k.lock()) {
            if (ask(c, 0, us)) {
                ++k.lowerings;
                __atomic_store_n(&k.lowered, 1u, __ATOMIC_SEQ_CST);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                // One that came back just now may not have seen it.
                if (!allRest(c) && __atomic_exchange_n(&k.lowered, 0u, __ATOMIC_SEQ_CST)) (void)ask(c, k.pace.now, us);
            }
            k.unlock();
        }
    }
    if (ways & kDeep) {
        const int64_t answer = armcpu_rest(kDeepState);
        if (answer < 0) {
            deepAnswer = answer;
            if (++deepRefused >= 8) __atomic_and_fetch(&ways, ~kDeep, __ATOMIC_RELAXED);
        } else {
            ++core.deeps;
            core.deepUs += micros(ticks() - t);
        }
    }
}

void leave(uint32_t cpu) {
    const uint32_t c = cpu / 4;
    Cluster &k = clusters[c];
    const uint64_t t = ticks();
    const uint64_t pass = a14::GroupRest::kPassUs * hz / 1000000;
    if (cores[cpu].rest.since && groups[c].rest.end(t, 4, pass)) (void)everybody.rest.end(t, kClusters, pass);
    (void)cores[cpu].rest.end(t, kDeepWorthUs * hz / 1000000);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&k.lowered, __ATOMIC_SEQ_CST)) return;
    while (!k.lock()) __asm__ volatile("yield");                // held for a few register writes at most, with interrupts off
    if (__atomic_exchange_n(&k.lowered, 0u, __ATOMIC_SEQ_CST)) {
        const uint64_t us = micros(t);
        uint64_t rest[4], quiet[2];
        rests(c, t, rest);
        quiets(c, quiet);
        const uint32_t level = k.pace.woke(us, rest, quiet);
        if (level == k.actual || ask(c, level, us)) k.pace.now = level;
        else k.pace.now = k.actual;
    }
    k.unlock();
}

void idle(uint32_t cpu, int entering) {
    if (cpu >= kCores || !(ways & (kSpeeds | kDeep))) return;
    if (entering) enter(cpu);
    else leave(cpu);
}
// The last core that is on, while the laptop sleeps. The timer that ends this is at most 100 ms away.
struct {
    bool wanted, may;                                           // may: for the sleep that comes
    uint32_t rests;
    int64_t refused;
} cluster = {false, false, 0, 0};
int rest() {
    if (!(ways & kSleep) || !(ways & kDeep)) return 0;
    if (cluster.may) {
        // The state is one that keeps everything (bit 30 clear). Linux still sets the interrupt interface again after it, so this does too.
        uint64_t mask, group, control, at;
        __asm__ volatile("mrs %0, icc_pmr_el1\n\tmrs %1, icc_igrpen1_el1\n\tmrs %2, cntv_ctl_el0\n\tmrs %3, cntv_cval_el0"
                         : "=r"(mask), "=r"(group), "=r"(control), "=r"(at));
        const int64_t answer = armcpu_rest(kClusterState);
        __asm__ volatile("msr icc_pmr_el1, %0\n\tmsr icc_igrpen1_el1, %1\n\tmsr cntv_cval_el0, %3\n\tmsr cntv_ctl_el0, %2\n\tisb"
                         :: "r"(mask), "r"(group), "r"(control & 3), "r"(at) : "memory");
        if (answer >= 0) { ++cluster.rests; return 1; }
        cluster.refused = answer;
        cluster.may = false;
    }
    return armcpu_rest(kDeepState) >= 0;
}

// What the chip's always-on part counted (qcom_stats.c, hamoa.dtsi: sram@c3f0000): how often the whole chip, its main supply and the memory
// went to sleep, and for how long. Only read.
A14_RARE void chipStats() {
    static volatile uint32_t *at;
    static bool tried;
    if (!tried) {
        tried = true;
        IODeviceMemory *memory = IODeviceMemory::withRange(0x0c3f0000, 4096);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        if (map) at = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    }
    for (uint32_t i = 0; at && i < 3; ++i) {
        uint32_t w[8] = {};
        uint64_t esr = 0;
        for (uint32_t n = 0; n < 8; ++n) if (!yoga_safe_mmio_rd32(at + (0x48 + 32 * i) / 4 + n, &w[n], &esr)) return;
        char name[5] = {};
        for (uint32_t n = 0; n < 4; ++n) { const char c = char(w[0] >> 8 * n); name[n] = c >= 'a' && c <= 'z' ? c : 0; }
        IOLog("A14 CPU: chip sleep %s: entries=%u ticks=%llu\n", name, w[1], uint64_t(w[7]) << 32 | w[6]);
    }
}
volatile bool onBattery;
bool mayWait;                                                   // kSaver
void saving() { for (Cluster &k : clusters) __atomic_store_n(&k.pace.saver, mayWait && onBattery, __ATOMIC_RELEASE); }
volatile bool sleptSince;                                       // for the thread, which says and marks it
uint64_t soon(uint32_t cpu) {
    if (!(ways & kSpeeds) || cpu >= kCores || cores[cpu].rest.since) return 0;
    const Cluster &k = clusters[cpu / 4];
    const uint64_t t = ticks();
    return k.on ? k.pace.soonUs(micros(t), runs(cpu, t)) * hz / 1000000 : 0;
}
const armcpu_power_board board = {idle, work, rest, soon};

// The first request for a cluster comes from here, and then from the cores.
A14_RARE bool openSpeeds(bool fake) {
    if (!fake && (!bus.letters.open(0x18b4e000, a14::CpuMail<MailBus>::kRoom) || !bus.bell.open(0x18830100, 8))) {
        IOLog("A14 CPU: no mailbox\n");
        return false;
    }
    for (uint32_t c = 0; c < kClusters; ++c) {
        Cluster &k = clusters[c];
        int result = 0;
        if (fake) {
            for (uint32_t i = 0; i < 12; ++i) k.speeds.add(710400 + 211200 * i, i);
            // The emulator has one core. The others count as resting, so that the lowest speed gets its turn.
            for (uint32_t i = 4 * c; i < 4 * c + 4; ++i) if (!cores[i].rests) {
                cores[i].rest.since = ticks();
                if (groups[c].rest.begin(cores[i].rest.since, 4)) (void)everybody.rest.begin(cores[i].rest.since, kClusters);
            }
            k.fast.at = &nowhere;
        } else result = learnSpeeds(mail, c, k.speeds);
        const a14::CpuSpeeds &s = k.speeds;
        IOLog("A14 CPU: cluster %u: result=%d flags=%x speeds=%u dropped=%u rest=%u us, word=%llx bell=%llx %x %x\n", c, result, s.flags, s.count,
              s.dropped, s.restUs, s.fast, s.bell, s.ringSet, s.ringKeep);
        char text[256];
        uint32_t used = 0;
        for (uint32_t i = 0; i < s.count && used + 24 < sizeof text; ++i)
            used += uint32_t(snprintf(text + used, sizeof text - used, " %u=%x", s.khz[i] / 1000, s.name[i]));
        if (used) IOLog("A14 CPU: cluster %u MHz:%s\n", c, text);
        if (result) return false;
        // The words lie in the memory of CPUCP and its neighbours. An address from anywhere else is not used.
        const auto near = [](uint64_t a) { return a >= 0x17000000 && a < 0x19000000 && !(a & 3); };
        if (s.fast && !(near(s.fast) && (!s.bell || near(s.bell)) && k.fast.open(s.fast, 4) && (!s.bell || k.bell.open(s.bell, 4)))) {
            k.fast.at = nullptr;
            IOLog("A14 CPU: cluster %u: the word is not usable, by mail then\n", c);
        }
    }
    return true;
}
A14_RARE void startSpeeds(bool early) {
    const uint64_t t = ticks(), us = micros(t);
    for (Cluster &k : clusters) {
        k.pace.speeds = &k.speeds;
        if (k.speeds.restUs > k.pace.lookUs) k.pace.lookUs = k.speeds.restUs;
        k.pace.leastUs = k.speeds.restUs;
        k.pace.early = early;
        k.pace.now = k.actual = k.speeds.count - 1;             // where the firmware has it
        k.pace.held = k.speeds.khz[k.actual];
        k.pace.keptAt = k.pace.looked = k.changed = k.asked = us;
        rests(uint32_t(&k - clusters), t, k.pace.rested);
        __atomic_store_n(&k.on, true, __ATOMIC_RELEASE);
    }
}

// What ended the rests since the last report, per second, and the device lines that interrupted the most.
A14_RARE void wakes(uint64_t us) {
    static uint32_t before[kClusters][5], looks;
    static uint64_t lines[64];
    if (!us) return;
    const auto rate = [us](uint64_t count) { return count * 1000000 / us; };
    for (uint32_t c = 0; c < kClusters; ++c) {
        uint32_t sum[5] = {}, since[5];
        for (uint32_t i = 4 * c; i < 4 * c + 4; ++i) {
            uint32_t by[4] = {};
            sum[4] += armcpu_wake_counts(i, by);
            for (uint32_t n = 0; n < 4; ++n) sum[n] += by[n];
        }
        for (uint32_t n = 0; n < 5; ++n) { since[n] = sum[n] - before[c][n]; before[c][n] = sum[n]; }
        IOLog("A14 CPU: cluster %u woken per s: timer=%llu other core=%llu device=%llu nothing=%llu, rests under 100 us=%llu\n", c, rate(since[0]),
              rate(since[1]), rate(since[2]), rate(since[3]), rate(since[4]));
    }
    char text[160] = "";
    uint32_t used = 0, line = 0;
    uint64_t count = 0;
    for (uint32_t slot = 0; slot < 64 && armcpu_line_count(slot, &line, &count); ++slot) {
        const uint64_t per = rate(count - lines[slot]);
        lines[slot] = count;
        if (per && used + 24 < sizeof text) used += uint32_t(snprintf(text + used, sizeof text - used, " %u:%llu", line, per));
    }
    const uint32_t looked = a14_usb_looks;
    static uint64_t early;
    const uint64_t now = armcpu_early_looks();
    IOLog("A14 CPU: interrupts per s:%s, USB looks=%llu, early looks=%llu\n", text, rate(looked - looks), rate(now - early));
    early = now;
    looks = looked;
}

A14_RARE void report() {
    static uint64_t before, rested[kClusters], deep[kClusters];
    const uint64_t t = ticks(), us = micros(t), time = us - before;
    before = us;
    for (uint32_t c = 0; c < kClusters; ++c) {
        Cluster &k = clusters[c];
        uint64_t rest = 0, down = 0, sum = 0, all = 0, low = 0, high = 0;
        uint32_t rests = 0, deeps = 0;
        for (uint32_t i = 4 * c; i < 4 * c + 4; ++i) {
            rest += micros(cores[i].rest.soFar(t));
            down += cores[i].deepUs;
            rests += cores[i].rests;
            deeps += cores[i].deeps;
        }
        uint64_t times[a14::CpuSpeeds::kMost];
        const boolean_t were = ml_set_interrupts_enabled(FALSE);
        while (!k.lock()) __asm__ volatile("yield");
        if (k.on) {                                             // the speed it has now counts up to here
            const uint64_t now = micros(ticks());
            k.spent[k.actual] += now - k.changed;
            k.changed = now;
        }
        for (uint32_t i = 0; i < k.speeds.count; ++i) {
            times[i] = k.spent[i];
            k.spent[i] = 0;
        }
        k.unlock();
        (void)ml_set_interrupts_enabled(were);
        for (uint32_t i = 0; i < k.speeds.count; ++i) {
            const uint64_t spent = times[i];
            all += spent;
            sum += spent * (k.speeds.khz[i] / 1000);
            if (!i) low = spent;
            if (i + 1 == k.speeds.count) high = spent;
        }
        IOLog("A14 CPU: cluster %u: %llu s, resting %llu%% (deep %llu%%), clock %llu MHz, %llu%% lowest %llu%% highest, now %u, changes=%u lowered=%u "
              "refused=%u limit=%u saver=%u, rests=%u deep=%u\n", c, time / 1000000, time ? (rest - rested[c]) * 25 / time : 0,
              time ? (down - deep[c]) * 25 / time : 0, all ? sum / all : 0, all ? low * 100 / all : 0, all ? high * 100 / all : 0,
              k.speeds.count ? k.speeds.khz[k.actual] / 1000 : 0, k.changes, k.lowerings, k.refused, k.pace.limit, unsigned(k.pace.saver), rests, deeps);
        rested[c] = rest;
        deep[c] = down;
    }
    wakes(time);
    if (deepRefused) IOLog("A14 CPU: deep rest refused %u times, answer %lld\n", deepRefused, deepAnswer);
}

// A start that hangs in one of the two leaves its mark, and after two of those that one stays off for a start.
A14_RARE bool mayGo(uint32_t at) {
    int mark = -1;
    for (unsigned i = 0; i < 30 && mark < 0; ++i) {
        if (i) IOSleep(1000);
        mark = a14_drive_mark(at, -1);
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    bool go = mark >= 0 && tries < 2;
    if (mark >= 0) go = a14_drive_mark(at, go ? kTry << 2 | (tries + 1) : 0) >= 0 && go;
    IOLog("A14 CPU: %s: mark=%d go=%u\n", at == kMarks[0] ? "speeds" : "deep rest", mark, unsigned(go));
    return go;
}

// After a sleep.
A14_RARE void awake() {
    IOLog("A14 CPU: cluster rests asleep=%u refused=%lld\n", cluster.rests, cluster.refused);
    if (a14_rest_ways & a14::kRestCores) chipStats();
}

A14_RARE void start(void *, wait_result_t) {
    uint32_t want = kSpeeds | kDeep | kSleep | kEarly | kCluster | kSaver;
    PE_parse_boot_argn("a14-cpu-power", &want, sizeof want);
    const bool fake = want & kFake;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    uint64_t has, now = 0;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(has));
    if ((has >> 4 & 15) >= 2) __asm__ volatile("mrs %0, s3_3_c4_c2_6" : "=r"(now));     // PSTATE.SSBS
    IOLog("A14 CPU: loads may pass stores=%llu (the chip says %llu)\n", now >> 12 & 1, has >> 4 & 15);
    if (!want || !hz) thread_terminate(current_thread());
    IOSleep(fake ? 5000 : 75000);
    armcpu_power_register(&board);
    mayWait = want & kSaver;
    saving();
    if (want & kSpeeds && (fake || mayGo(kMarks[0])) && openSpeeds(fake)) {
        startSpeeds(want & kEarly);
        __atomic_or_fetch(&ways, kSpeeds | (want & kSleep), __ATOMIC_RELEASE);
    }
    report();
    IOSleep(10000);
    report();
    if (want & kDeep) {
        // The mark comes first, so that a firmware that does not answer this costs two starts at most. It also keeps the emulator, which has no
        // drive mark, from an SMC that is an undefined instruction there.
        const bool may = fake || mayGo(kMarks[1]);
        const int64_t features = may ? armcpu_power_features() : -1;
        const bool go = features >= 0;
        IOLog("A14 CPU: PSCI rest features=%lld, deep rest %s\n", features, go ? "on" : "off");
        if (go) __atomic_or_fetch(&ways, kDeep | (want & kSleep), __ATOMIC_RELEASE);
    }
    if (fake) __atomic_or_fetch(&ways, kFake, __ATOMIC_RELEASE);
    cluster.wanted = want & kCluster;
    for (uint32_t round = 0;; ++round) {
        assert_wait_timeout(event_t(&sleptSince), THREAD_UNINT, round ? 60000 : 30000, NSEC_PER_MSEC);
        if (__atomic_load_n(&sleptSince, __ATOMIC_ACQUIRE)) clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
        if (__atomic_exchange_n(&sleptSince, false, __ATOMIC_ACQ_REL)) awake();
        report();
        if (!round && !fake) for (uint32_t at : kMarks) (void)a14_drive_mark(at, 0);
    }
}
}  // namespace

// From A14BatteryService.cpp, with each reading.
extern "C" void a14_cpu_on_battery(bool yes) {
    onBattery = yes;
    saving();
}

// The highest speed that a cluster may run at, 0 for any. For the code that watches the temperature.
extern "C" void a14_cpu_limit_khz(uint32_t cluster, uint32_t khz) {
    if (cluster >= kClusters) return;
    Cluster &k = clusters[cluster];
    __atomic_store_n(&k.pace.limit, khz, __ATOMIC_RELEASE);
    if (!(__atomic_load_n(&ways, __ATOMIC_ACQUIRE) & kSpeeds) || !k.on) return;
    const boolean_t were = ml_set_interrupts_enabled(FALSE);
    while (!k.lock()) __asm__ volatile("yield");
    const uint32_t level = k.pace.pick();
    if (level < k.actual && ask(cluster, level, micros(ticks()))) k.pace.now = level;
    k.unlock();
    (void)ml_set_interrupts_enabled(were);
}

// Called by A14Sleep.cpp on the last core, with interrupts off and the other cores switched off.
extern "C" void a14_cpu_power_sleep(bool sleeping) {
    if (!(ways & kSleep) || !(ways & kSpeeds)) return;
    const uint64_t us = micros(ticks());
    if (sleeping) __atomic_store_n(&mailTaken, 0u, __ATOMIC_RELEASE);
    for (uint32_t c = 0; c < kClusters; ++c) {
        Cluster &k = clusters[c];
        k.unlock();
        k.lowered = 0;
        const uint32_t level = sleeping ? 0 : k.speeds.count - 1;
        if (ask(c, level, us)) k.pace.now = level;
        k.pace.held = k.speeds.khz[level];
        k.pace.keptAt = k.pace.looked = us;
    }
    if (!sleeping) for (Core &core : cores) if (core.rests) core.rest.since = 0;     // the emulator's absent cores go on resting
}

// From A14Sleep.cpp's thread before a sleep, and after it, sometimes twice.
extern "C" A14_RARE void a14_power_asleep(bool asleep) {
    static uint32_t before;
    if (!asleep) {
        a14_gpu_asleep(0);
        if (!__atomic_exchange_n(&before, 0u, __ATOMIC_ACQ_REL)) return;
        cluster.may = false;
        __atomic_store_n(&sleptSince, true, __ATOMIC_RELEASE);
        thread_wakeup(event_t(&sleptSince));
        return;
    }
    __atomic_store_n(&before, 1u, __ATOMIC_RELEASE);
    // 550 MHz is a clock that the GPU has every day. The lowest one has not run on the laptop.
    const bool asked = a14_rest_ways & a14::kRestCores;
    a14_gpu_asleep(asked ? 1 : 2);
    cluster.may = (asked || ways & kFake) && cluster.wanted && !cluster.refused;
}

extern "C" A14_RARE void a14_cpu_power_probe(void)
{
    thread_t thread = nullptr;
    if (kernel_thread_start(start, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
