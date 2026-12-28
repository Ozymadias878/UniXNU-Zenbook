// SPDX-License-Identifier: BSD-2-Clause-Patent
// The power button. A short press sends the laptop to sleep and wakes it again, and turns the screen on when macOS has turned it off.
// The key belongs to the PMIC, which turns the laptop off by itself after a long hold. This only reads the key's level and writes nothing
// to the PMIC, so that stays as it is. No interrupt is set up, so a thread looks twenty times a second and the last core forty times in
// a sleep (A14Sleep.cpp). On the laptop a tap took 67 ms.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include "A14PowerButton.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

extern "C" {
bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);
void a14_keyboard_tap(void);                             // A14Input.cpp
extern volatile uint32_t native_legacy_swapstat[16];     // 8: black screens, 11: pictures shown
}

namespace {
constexpr uint32_t kPassMs = 50, kGoingMs = 25, kAgainMs = 15, kMostFailures = 20;

struct Arbiter {
    static constexpr uint32_t kBase[3] = {0x0c400000, 0x0c42d000, 0x0c440000}, kBytes[3] = {0x3000, 0x1000, 0x8000};
    volatile uint32_t *at[3];

    volatile uint32_t *find(uint32_t address) const {
        for (unsigned i = 0; i < 3; ++i) if (address - kBase[i] < kBytes[i] && at[i]) return at[i] + (address - kBase[i]) / 4;
        return nullptr;
    }
    // Without a mapping, or after a fault, a read says 0, which is no arbiter and no answer.
    uint32_t read(uint32_t address) const {
        uint32_t value = 0;
        uint64_t esr = 0;
        auto *reg = find(address);
        return reg && yoga_safe_mmio_rd32(reg, &value, &esr) ? value : 0;
    }
    void write(uint32_t address, uint32_t value) const {
        uint64_t esr = 0;
        if (auto *reg = find(address)) (void)yoga_safe_mmio_wr32(reg, value, &esr);
    }
    void delay(uint32_t us) const { IODelay(us); }
};
constinit Arbiter arbiter = {};
constinit a14::PowerKey<Arbiter> key(arbiter);
constinit a14::PowerPress press;
constinit a14::Darkness darkness;
constinit a14::ScreenOn screen;
bool ready;
bool woke;                               // the button ended a sleep, for the thread
enum News : uint32_t { kNone, kGoing, kStays, kSlept };
uint32_t news;                           // about a sleep, for the thread
struct { uint32_t looks, failed, down, state; int last; bool wished; } asleep;     // what the last core saw in this sleep

uint64_t now() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

A14_RARE bool open() {
    for (unsigned i = 0; i < 3; ++i) {
        IODeviceMemory *memory = IODeviceMemory::withRange(Arbiter::kBase[i], Arbiter::kBytes[i]);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        if (!map) return false;
        arbiter.at[i] = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    }
    return key.find();
}

A14_RARE void act(a14::PowerPress::Action action) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    IOLog("A14 power button: %u ms, %s\n", press.held, action == a14::PowerPress::Sleep ? "sleep" : action ? "screen on" : "nothing");
    if (!root || !action) return;
    if (action == a14::PowerPress::Light) screen.begin(now());
    // The lid's message is the one that counts as the user's input for the power manager (A14Sleep.cpp).
    root->receivePowerNotification(action == a14::PowerPress::Sleep ? uint32_t(kIOPMSleepNow) : kIOPMClamshellOpened | 1u << 16);
}

A14_RARE void lightUp() {
    if (__atomic_exchange_n(&woke, false, __ATOMIC_ACQUIRE)) screen.begin(now());
    if (!screen.on) return;
    const auto news = screen.step(now(), native_legacy_swapstat[11]);
    if (news == a14::ScreenOn::Tap) a14_keyboard_tap();
    else if (news) IOLog("A14 power button: %s after %llu ms, taps=%u\n", news == a14::ScreenOn::Shown ? "picture" : "still NO picture",
                         now() - screen.began, screen.taps);
}

A14_RARE void watch(void *, wait_result_t) {
    const bool found = open();
    const int first = key.status();
    IOLog("A14 power button: %s, place=%d status=%x\n", first < 0 ? "NOT found" : "ready", found ? key.place : -1, unsigned(first));
    if (first < 0) thread_terminate(current_thread());
    press.pause(now());
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    for (uint32_t failures = 0; failures < kMostFailures;) {
        const uint32_t heard = __atomic_exchange_n(&news, uint32_t(kNone), __ATOMIC_ACQUIRE);
        if (heard == kSlept) press.pause(now());
        else if (heard == kGoing) press.goes(now());
        else if (heard == kStays && press.stays(now())) act(a14::PowerPress::Light);
        lightUp();
        const bool dark = darkness.step(native_legacy_swapstat[8], native_legacy_swapstat[11]);
        const int status = key.status();
        failures = status < 0 ? failures + 1 : 0;
        const bool was = press.down, wished = press.wished;
        const auto action = press.step(status >= 0 && status & a14::PowerKey<Arbiter>::kDown, now(), dark);
        if (action || (was && !press.down)) act(action);
        if (press.wished && !wished) IOLog("A14 power button: pressed on the way to sleep, so the sleep will end at once\n");
        IOSleep(press.unsure() ? kAgainMs : press.going ? kGoingMs : kPassMs);
    }
    __atomic_store_n(&ready, false, __ATOMIC_RELEASE);
    IOLog("A14 power button: no answer any more\n");
    thread_terminate(current_thread());
}
}  // namespace

// For the last core in a sleep, with interrupts off: begin, look (whether the key ends the sleep), end.
extern "C" A14_RARE void a14_power_button_sleep(bool over) {
    if (over) {
        asleep.wished = press.wished;
        asleep.state = key.state;
        __atomic_store_n(&news, uint32_t(kSlept), __ATOMIC_RELEASE);
        return;
    }
    asleep = {};
    press.asleep();
}
extern "C" bool a14_power_button_wakes(void) {
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return false;
    const int status = key.status();
    const bool down = status >= 0 && status & a14::PowerKey<Arbiter>::kDown;
    ++asleep.looks;
    asleep.failed += status < 0;
    asleep.down += down;
    asleep.last = status;
    // A look without an answer says nothing about the key, but a press from before the sleep still counts.
    return status < 0 ? press.wished : press.wakes(down);
}
// From threads: macOS begins to go to sleep, or did not sleep after all; and what the sleep looked like.
extern "C" A14_RARE void a14_power_button_going(bool going) {
    // A sleep that is over says more than that macOS runs again.
    uint32_t none = kNone;
    if (going) __atomic_store_n(&news, uint32_t(kGoing), __ATOMIC_RELEASE);
    else (void)__atomic_compare_exchange_n(&news, &none, uint32_t(kStays), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}
extern "C" A14_RARE void a14_power_button_tell(bool byButton) {
    if (byButton) __atomic_store_n(&woke, true, __ATOMIC_RELEASE);
    IOLog("A14 power button: in the sleep looks=%u failed=%u down=%u last=%x state=%x, pressed before it=%u\n", asleep.looks, asleep.failed,
          asleep.down, unsigned(asleep.last), asleep.state, asleep.wished);
}

extern "C" A14_RARE void a14_power_button_probe(void) {
    thread_t thread = nullptr;
    if (kernel_thread_start(watch, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
