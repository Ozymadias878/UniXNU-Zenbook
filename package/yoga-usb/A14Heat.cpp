// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reads the chip's temperature sensors, tells them to the controller that runs the fan, and limits the CPU clock when it gets too hot.
// The sensors are only read: their limits stay as the firmware set them. At 115 degrees the system shuts down. The fan itself is never
// switched, the EC decides about it. A14Input.cpp powers the I2C engine and hands it over with a14_heat_bus().
// Boot argument a14-heat: 0 off, 2 and 3 (shuts down after 60 s) are the emulator's tests, else on.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "A14HidI2c.h"
#include "A14Heat.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

extern "C" {
bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);
// The CPU clock's driver replaces this one. 0 is no limit, and the lower limit of all callers counts.
void a14_cpu_limit_khz(uint32_t cluster, uint32_t khz);
bool a14_heat_sensors(void);
int a14_heat_gpu(void);
void a14_heat_bus(volatile uint32_t *engine);
void a14_heat_asleep(bool first);
void a14_heat_panic(void);
void a14_heat_leave(void);
void a14_heat_probe(void);
int reboot_kernel(int howto, char *message);        // bsd/kern/kern_shutdown.c
struct proc *proc_find(int pid);
int proc_rele(struct proc *);
void yoga_power_down(bool restart);                 // YogaBootLog.cpp
void a14_shut_down(const char *why);
}

namespace {
constexpr uint32_t kTopKhz[2] = {2976000, 3245000};      // measured in the logs, one for each cluster

const volatile uint32_t *sensors[3];     // tsens0 and 1: a cluster each, 1 to 10. tsens2: the GPU, 5 to 8 (purwa.dtsi).
volatile uint32_t *engine;
bool clockless;                          // nobody replaced a14_cpu_limit_khz
bool started, using_, quiet, over;       // quiet: no thread can run any more. over: the system restarts
uint8_t firmwares = 75;                  // what the EC had before us
uint32_t faults;

struct Io {
    uint32_t read(uint32_t reg) {
        uint32_t value = 0;
        uint64_t esr = 0;
        if (!yoga_safe_mmio_rd32(engine + reg / 4, &value, &esr)) ++faults;
        return value;
    }
    void write(uint32_t reg, uint32_t value) {
        uint64_t esr = 0;
        if (!yoga_safe_mmio_wr32(engine + reg / 4, value, &esr)) ++faults;
    }
    void delay(unsigned us) { IODelay(us); }
    void sleep(unsigned ms) { if (quiet) IODelay(1000 * ms); else IOSleep(ms); }
} io;
a14::GeniI2c<Io> bus(io);
a14::FanController<a14::GeniI2c<Io>> fan{bus};
uint32_t asleepTicks, asleepTold, asleepMissed;

A14_RARE bool openSensors() {
    if (__atomic_load_n(&sensors[2], __ATOMIC_ACQUIRE)) return true;
    for (unsigned i = 0; i < 3; ++i) {
        IODeviceMemory *memory = IODeviceMemory::withRange(0x0c271000 + 0x1000 * i, 0x1000);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;    // for good
        OSSafeReleaseNULL(memory);
        const auto *at = map ? reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        uint32_t value = 0;
        uint64_t esr = 0;
        if (!at || !yoga_safe_mmio_rd32(at + 0xa0 / 4, &value, &esr)) return false;
        __atomic_store_n(&sensors[i], at, __ATOMIC_RELEASE);
    }
    return true;
}
int hottestOf(unsigned block, unsigned from, unsigned to) {
    const auto *at = __atomic_load_n(&sensors[block], __ATOMIC_ACQUIRE);
    int most = a14::kNoTemperature;
    for (unsigned s = from; at && s <= to; ++s) {
        const int value = a14::sensorTemperature(at[(0xa0 + 4 * s) / 4]);
        if (value > most) most = value;
    }
    return most;
}
// All of it, and nothing when one of the three parts says nothing.
int hottest(int *cpu, int *gpu) {
    const int a = hottestOf(0, 1, 10), b = hottestOf(1, 1, 10);
    *gpu = hottestOf(2, 5, 8);
    *cpu = a == a14::kNoTemperature || b == a14::kNoTemperature ? a14::kNoTemperature : a > b ? a : b;
    return *cpu == a14::kNoTemperature || *gpu == a14::kNoTemperature ? a14::kNoTemperature : *cpu > *gpu ? *cpu : *gpu;
}

A14_RARE void limitClock(unsigned percent) {
    for (uint32_t c = 0; c < 2; ++c) a14_cpu_limit_khz(c, percent >= 100 ? 0 : kTopKhz[c] / 100 * percent);
}

// For anyone who wants to look: ioreg -c IOResources -d 1
A14_RARE void publish(int cpu, int gpu, unsigned percent, bool known) {
    OSDictionary *values = OSDictionary::withCapacity(6);
    if (!values) return;
    const auto put = [&](const char *name, int value) {
        OSNumber *number = OSNumber::withNumber((unsigned long long)(long long)value, 32);
        if (number) values->setObject(name, number);
        OSSafeReleaseNULL(number);
    };
    put("CPU", cpu / 10);
    put("GPU", gpu / 10);
    put("Board", fan.boardTemperature());
    put("FanRPM", known ? fan.rpm : -1);
    put("CPULimitPercent", int(percent));
    IOService::getResourceService()->setProperty("A14Heat", values);
    values->release();
}

// As Shut Down in the menu does it, but without asking the programs. A thread of its own: the fan has to be told until the end.
A14_RARE void leave(void *why, wait_result_t) {
    constexpr int kHalt = 8;                 // RB_HALT
    // It panics when launchd does not run yet, or, as in the emulator, never.
    if (struct proc *launchd = proc_find(1)) {
        proc_rele(launchd);
        (void)reboot_kernel(kHalt, static_cast<char *>(why));
    } else IOLog("A14 heat: no launchd\n");
    thread_terminate(current_thread());
}
A14_RARE void guard(a14::Danger &danger, int hottest) {
    const auto what = danger.step(hottest);
    if (what == a14::Danger::kShutDown) a14_shut_down("too hot");
    if (what != a14::Danger::kCut) return;
    IOLog("A14 heat: still TOO HOT, power off\n");
    yoga_power_down(false);
}

A14_RARE void watch(void *, wait_result_t) {
    IOLog("A14 heat: critical limits of the firmware %x %x %x, on %x %x %x\n", sensors[0][0x64 / 4] & 0xfff, sensors[1][0x64 / 4] & 0xfff,
          sensors[2][0x74 / 4] & 0xfff, sensors[0][1], sensors[1][1], sensors[2][1]);
    a14::FanStory story;
    a14::HeatLimit limit;
    a14::FanTrust trust;
    a14::Danger danger;
    a14::FanNews news;
    bool ready = false, looked = false, knew = false;
    unsigned percent = 100;
    int most = a14::kNoTemperature;
    uint32_t failed = 0, slowed = 0, said = 0;
    unsigned least = 100;
    for (uint32_t turn = 0;; ++turn) {
        int cpu, gpu;
        const int now = hottest(&cpu, &gpu);
        if (now > most) most = now;
        story.push(now);
        guard(danger, now);
        if (turn % 4 == 3) {
            bool answered = false, kept = false;
            uint8_t told = 0;
            __atomic_store_n(&using_, true, __ATOMIC_SEQ_CST);
            const bool there = __atomic_load_n(&engine, __ATOMIC_ACQUIRE) && !__atomic_load_n(&over, __ATOMIC_SEQ_CST);
            ready = ready && there;
            if (there && (!ready || failed % 8 == 7)) ready = bus.init();
            if (ready && !looked && (looked = fan.look())) {
                if (fan.told > firmwares && fan.told < 120) firmwares = fan.told;
                IOLog("A14 heat: before the first word the EC had %u C, fan %u rpm, board %u/%u/%u C\n", fan.told, fan.rpm, fan.board[0],
                      fan.board[1], fan.board[2]);
            }
            if (looked && ready) {
                told = story.tell();
                answered = fan.tell(told) && fan.look();
                kept = fan.told == told;
            }
            __atomic_store_n(&using_, false, __ATOMIC_SEQ_CST);
            if (there && !(answered && kept)) ++failed;
            trust.step(answered, kept, told, fan.rpm);
            publish(cpu, gpu, percent, trust.known());
            if (answered && news.step(fan.rpm))
                IOLog("A14 heat: fan %u rpm, told %u, board %u/%u/%u\n", fan.rpm, told, fan.board[0], fan.board[1], fan.board[2]);
        } else if (looked && ready && fan.boardTemperature() >= 55) {     // the clock limit needs it fresh: up to a degree a second under full load
            __atomic_store_n(&using_, true, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&engine, __ATOMIC_ACQUIRE) && !__atomic_load_n(&over, __ATOMIC_SEQ_CST)) (void)fan.lookAtBoard();
            __atomic_store_n(&using_, false, __ATOMIC_SEQ_CST);
        }
        const bool known = trust.known();
        if (known != knew || (turn == 120 && !known))
            IOLog("A14 heat: fan %s, bus=%u failed=%u kept=%u of %u rpm=%u status=%x faults=%u\n", known ? "follows" : "NOT known",
                  unsigned(ready), failed, fan.told, story.tell(), fan.rpm, bus.lastStatus, faults);
        knew = known;
        const unsigned next = limit.step(now, known ? fan.boardTemperature() : 0, known);
        if (next < 100) ++slowed;
        if (next < least) least = next;
        if (next != percent) {
            const bool first = next < percent && percent == 100 && ++said <= 20;
            limitClock(percent = next);
            if (first)
                IOLog("A14 heat: hot, CPU %d GPU %d board %d, slower%s\n", cpu, gpu, fan.boardTemperature(),
                      clockless ? " (no clock control)" : "");
        }
        if (turn % 120 == 119) {
            IOLog("A14 heat: CPU %d GPU %d most %d, told %u C, fan %u rpm, board %u/%u/%u, clock %u%%, slowed %u s to %u%%, failed=%u, asleep told=%u missed=%u\n",
                  cpu, gpu, most, fan.told, fan.rpm, fan.board[0], fan.board[1], fan.board[2], percent, slowed / 2, least, failed, asleepTold, asleepMissed);
            most = a14::kNoTemperature;
            slowed = 0;
            least = 100;
        }
        IOSleep(500);
    }
}

// The emulator has neither sensors nor an EC. The clocks' side and the property can still run.
A14_RARE void test(void *, wait_result_t) {
    a14::HeatLimit limit;
    unsigned least = 100;
    for (unsigned i = 0; i < 12; ++i) if (limit.step(1000, 40, true) < least) least = limit.percent;
    limitClock(least);
    publish(1000, 900, least, false);
    limitClock(100);
    OSObject *is = IOService::getResourceService()->copyProperty("A14Heat");
    a14_heat_asleep(true);
    a14_heat_asleep(false);
    a14_heat_panic();
    IOLog("A14 heat test: least=%u gpu=%d %s\n", least, a14_heat_gpu(), least == 50 && OSDynamicCast(OSDictionary, is) ? "PASS" : "FAIL");
    OSSafeReleaseNULL(is);
    thread_terminate(current_thread());
}
A14_RARE void testShutDown(void *, wait_result_t) {
    a14::Danger danger;
    IOSleep(60000);
    for (;; IOSleep(500)) guard(danger, a14::Danger::kCritical);
}
}  // namespace

extern "C" __attribute__((weak, noinline)) void a14_cpu_limit_khz(uint32_t, uint32_t) { clockless = true; }

// For the GPU's clock, which may start before the probe. Once is enough.
extern "C" A14_RARE bool a14_heat_sensors(void) { return openSensors(); }
// The hottest of the GPU's sensors in tenths of a degree, or kNoTemperature.
extern "C" int a14_heat_gpu(void) { return hottestOf(2, 5, 8); }

extern "C" A14_RARE void a14_heat_bus(volatile uint32_t *at) { __atomic_store_n(&engine, at, __ATOMIC_RELEASE); }

// Every 100 ms on the last core in a sleep, with interrupts off. The EC keeps what it was told last, so somebody has to go on.
extern "C" void a14_heat_asleep(bool first) {
    if (first) asleepTicks = 0;
    if (!engine || !started || asleepTicks++ % 20) return;
    if (__atomic_load_n(&using_, __ATOMIC_SEQ_CST)) { ++asleepMissed; return; }     // the thread was stopped in the middle of a transfer
    int cpu, gpu;
    quiet = true;
    if (fan.tell(a14::FanStory::asleep(hottest(&cpu, &gpu)))) ++asleepTold;
    else ++asleepMissed;
    quiet = false;
}

// After a panic nobody measures any more, so the fan runs until the restart. The other cores are stopped and the log is saved.
extern "C" A14_RARE void a14_heat_panic(void) {
    if (!engine || !started) return;
    quiet = true;
    if (bus.init()) (void)fan.tell(a14::FanStory::kSilent);
}

// The EC keeps its value over a restart and also while the laptop is off (a14-usb-43 found the 55 C of a14-usb-42), and what starts next may
// never tell it another one.
extern "C" A14_RARE void a14_heat_leave(void) {
    __atomic_store_n(&over, true, __ATOMIC_SEQ_CST);
    if (!engine || !started) return;
    for (unsigned i = 0; i < 300 && __atomic_load_n(&using_, __ATOMIC_SEQ_CST); ++i) IOSleep(1);
    if (bus.init()) (void)fan.tell(firmwares);
}

extern "C" A14_RARE void a14_heat_probe(void) {
    unsigned mode = 1;
    PE_parse_boot_argn("a14-heat", &mode, sizeof mode);
    if (!mode) return;
    const bool real = mode != 2 && mode != 3;
    if (real && !openSensors()) {
        IOLog("A14 heat: no sensors, NOT started\n");
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(real ? watch : mode == 2 ? test : testShutDown, nullptr, &thread) != KERN_SUCCESS) return;
    thread_deallocate(thread);
    started = real;
}

// Also for the battery (A14BatteryService.cpp). `why` has to stay in memory.
extern "C" A14_RARE void a14_shut_down(const char *why)
{
    IOLog("A14 power: %s, shutting down\n", why);
    thread_t thread = nullptr;
    if (kernel_thread_start(leave, const_cast<char *>(why), &thread) != KERN_SUCCESS) yoga_power_down(false);
    else thread_deallocate(thread);
}
