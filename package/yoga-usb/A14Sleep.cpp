// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sleep and wake. macOS sleeps as on a Mac: programs and drivers are told, the other cores go off (PSCI CPU_OFF), and the first core waits
// in ArmCpu's platform sleep (patches/armcpu/a14-platform-sleep.patch). Every device keeps its power, above all the USB drive that macOS
// runs from, so nothing has to be started again. Adapted from UniXNU-sheng ShengSleep.cpp, but for the wake: no interrupt of the lid or
// the keyboard is set up on the A14, so the waiting core looks at both lines ten times a second.
// - Before the sleep, everything macOS has written goes to the drive, and then the log.
// - The panel is an OLED, so the last core paints it black. After the wake a grey mark at the top left says that the core came back;
//   WindowServer's first picture covers both.
// - The lid is a hall sensor on GPIO 92, low when closed. The keyboard holds GPIO 67 low while a key press waits to be read,
//   and the touchpad does the same with GPIO 3.
// - USB mice and keyboards are suspended, and their ports show when one asks for the wake (A14Ports.cpp).
// Boot argument a14-sleep-test=N, for the emulator: sleep by itself 60 s after the start, and wake after N seconds.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "A14Sleep.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

// ArmCpuSleep.h with a14-platform-sleep.patch.
struct armcpu_sleep_board {
    void (*prepare)(void);
    int (*should_wake)(uint32_t intid);
    void (*restore)(void);
    const uint32_t *wake_spis;
    uint32_t wake_spi_count;
    int (*tick)(void);
    uint32_t tick_ms;
};
struct armcpu_sleep_stats {
    uint32_t phase, entries, spurious, last_intid, last_reason, cpu_off_failures;
    uint64_t asleep_ticks;
    uint32_t masked, ticks, unarmed;
};
static_assert(sizeof(armcpu_sleep_board) == 56 && sizeof(armcpu_sleep_stats) == 48, "ArmCpuSleep.h differs");

extern "C" {
int armcpu_sleep_register(const struct armcpu_sleep_board *);
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats;
void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds));
bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);
int sync_internal(void);
void yoga_data_commit(void) __attribute__((weak));
void yoga_bootlog_critical(void);
int PE_current_console(PE_Video *info);
void a14_heat_asleep(bool first);              // A14Heat.cpp: goes on telling the fan's controller the temperature
void a14_keyboard_light_asleep(bool asleep);   // A14Input.cpp
bool a14_ports_waking(void);                   // A14Ports.cpp
extern volatile uint64_t a14_asleep_ticks;     // YogaUsbTransport.cpp: its clock stands still in a sleep
void a14_cpu_power_sleep(bool sleeping);        // A14CpuPower.cpp
void sheng_wifi_sleep_radio(int sleeping) __attribute__((weak));   // WifiNet.cpp: off, or on again if it was off for a sleep
}

namespace {
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kLidPin = 92, kKeyPin = 67, kTouchPin = 3, kTickMs = 100, kSaveSeconds = 30;
constexpr IOOptionBits kWakeEventSource = 1;            // kIOPMWakeEventSource (IOPMPrivate.h)
constexpr uint32_t kAsUserInput = 1u << 16;             // kIOPMSetValue

volatile uint32_t *lidPin, *keyPin, *touchPin;                     // null when the pins do not answer
volatile uint32_t *screen;
uint64_t screenBytes;
uint32_t screenRow;
a14::LidWatch lid;
a14::WakeWatch wake;
a14::WallClock wall;
a14::WakeWatch::Cause cause;
bool closedBefore;
void *saveFor;                                          // the power manager waits for this to be acknowledged
uint64_t sleptAt;
bool woke;                                              // not said yet

const char *causeName() {
    return cause == a14::WakeWatch::Lid ? "A14 lid" : cause == a14::WakeWatch::Key ? "A14 key" :
        cause == a14::WakeWatch::Touch ? "A14 touchpad" :
        cause == a14::WakeWatch::Usb ? "A14 USB" : "A14 timer";
}
uint64_t counter() {
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
    return value;
}
uint64_t counterHz() {
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}
bool low(volatile uint32_t *pin) { return pin && !(pin[1] & 1); }

// ---- On the last core, with interrupts off ----

void prepare() {
    cause = a14::WakeWatch::Nothing;
    wake.begin(lid.trusted, closedBefore || low(lidPin));
    for (uint64_t i = 0; screen && i < screenBytes / 4; ++i) screen[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    a14_cpu_power_sleep(true);                          // the lowest speed, once the screen is black
    sleptAt = counter();
    a14_heat_asleep(true);
}
int tick() {
    a14_heat_asleep(false);
    cause = wake.step(low(lidPin), low(keyPin), low(touchPin), a14_ports_waking());
    return cause != a14::WakeWatch::Nothing;
}
void restore() {
    a14_cpu_power_sleep(false);
    a14_asleep_ticks = a14_asleep_ticks + (counter() - sleptAt);
    for (uint32_t y = 0; screen && y < 8; ++y)
        for (uint32_t x = 0; x < 64; ++x) screen[y * screenRow / 4 + x] = 0x404040;
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&woke, true, __ATOMIC_RELEASE);
}
const armcpu_sleep_board board = {prepare, nullptr, restore, nullptr, 0, tick, kTickMs};

// XNU asks at the wake how late it is, and says when the time is set.
int readClock(uint64_t *seconds) { return wall.seconds(counter(), counterHz(), seconds) ? 0 : 1; }
void setClock(uint64_t seconds) {
    wall.counter = counter();
    wall.microseconds = seconds * 1000000;
}

// ---- In threads ----

A14_RARE void radio(bool sleeping) { if (sheng_wifi_sleep_radio) sheng_wifi_sleep_radio(sleeping); }
A14_RARE void save() {
    radio(true);
    a14_keyboard_light_asleep(true);
    sync_internal();
    if (yoga_data_commit) yoga_data_commit();           // says itself whether everything is on the drive
    clock_sec_t seconds;
    clock_usec_t micro;
    clock_get_calendar_microtime(&seconds, &micro);
    wall.counter = counter();
    wall.microseconds = uint64_t(seconds) * 1000000 + micro;
    IOLog("A14 sleep: saved, going to sleep\n");
    yoga_bootlog_critical();
}

// Every wake is a dark one at first, which goes back to sleep and tells nobody but the drivers. Somebody opened the lid or pressed a key,
// so say so: the lid's message is the one that counts as the user's input.
A14_RARE void awake(IOPMrootDomain *root) {
    const volatile struct armcpu_sleep_stats &s = armcpu_sleep_stats;
    IOLog("A14 sleep: awake by %s after %llu ms, sleeps=%u looks=%u reason=%u spurious=%u unarmed=%u core failures=%u\n",
          cause ? causeName() : "nothing", s.asleep_ticks * 1000 / counterHz(), s.entries, s.ticks, s.last_reason, s.spurious,
          s.unarmed, s.cpu_off_failures);
    if (!cause) return;
    radio(false);
    a14_keyboard_light_asleep(false);
    root->claimSystemWakeEvent(root, kWakeEventSource, causeName());
    root->receivePowerNotification(kIOPMClamshellOpened | kAsUserInput);
}

// The first thing the power manager says after a sleep. It may sleep again within 160 ms, so this cannot wait for the watch thread.
A14_RARE IOReturn capability(void *, void *, natural_t message, IOService *, void *argument, vm_size_t) {
    if (message != kIOMessageSystemCapabilityChange) return kIOReturnUnsupported;
    auto *change = static_cast<IOPMSystemCapabilityChangeParameters *>(argument);
    change->maxWaitForReply = 0;
    if (change->toCapabilities & kIOPMSystemCapabilityCPU && __atomic_exchange_n(&woke, false, __ATOMIC_ACQUIRE))
        awake(IOService::getPMRootDomain());
    return kIOReturnSuccess;
}

A14_RARE IOReturn sleepWake(void *, void *, natural_t message, IOService *, void *argument, vm_size_t) {
    if (message == kIOMessageSystemWillSleep) {
        closedBefore = lid.closed;
        IOLog("A14 sleep: asked to sleep, lid %s\n", closedBefore ? "closed" : "open");
        cause = a14::WakeWatch::Nothing;
        auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
        note->returnValue = kSaveSeconds * 1000000;     // at most; the watch thread answers when it has saved
        __atomic_store_n(&saveFor, note->powerRef, __ATOMIC_RELEASE);
    }
    // Also when the sleep did not happen.
    if (message == kIOMessageSystemHasPoweredOn) {
        radio(false);
        a14_keyboard_light_asleep(false);
    }
    return kIOReturnSuccess;
}

A14_RARE volatile uint32_t *mapPin(uint32_t pin) {
    IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + pin * 0x1000ull, 0x1000);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
    OSSafeReleaseNULL(memory);
    auto *at = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
    uint32_t value = 0;
    uint64_t esr = 0;
    return at && yoga_safe_mmio_rd32(at, &value, &esr) && yoga_safe_mmio_rd32(at + 1, &value, &esr) ? at : nullptr;
}

A14_RARE void open(uint32_t test) {
    if (!test) {
        lidPin = mapPin(kLidPin);
        keyPin = mapPin(kKeyPin);
        touchPin = mapPin(kTouchPin);
    }
    if (lidPin) {
        // As Linux sets it on this laptop: a plain input without a pull. The keyboard's pin is A14Input.cpp's.
        const uint32_t was = lidPin[0], set = was & ~(3u | 0xfu << 2 | 1u << 9);
        uint64_t esr = 0;
        if (set != was) yoga_safe_mmio_wr32(lidPin, set, &esr);
        IOLog("A14 sleep: lid pin %x to %x, level %u, key level %u, touchpad level %u\n", was, set, lidPin[1] & 1, keyPin ? keyPin[1] & 1 : 9,
              touchPin ? touchPin[1] & 1 : 9);
    }
    PE_Video video = {};
    if (!PE_current_console(&video) && video.v_baseAddr && video.v_depth == 32) {
        // Write-combined, as every other mapping of it.
        IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr, uint64_t(video.v_rowBytes) * video.v_height);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(memory);
        if (map) {
            screenRow = uint32_t(video.v_rowBytes);
            screenBytes = map->getLength();
            screen = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        }
    }
}

A14_RARE void sleepNow(IOPMrootDomain *root) {
    // ArmCpu tells the scheduler that all cores are there once it has started the others, and the emulator has one.
    if (ml_get_topology_info()->num_cpus == 1) ml_cpu_init_completed();
    // No loginwindow says in the emulator that the start is over, and the power manager waits for that.
    OSDictionary *done = OSDictionary::withCapacity(1);
    if (done) {
        done->setObject("System Boot Complete", kOSBooleanTrue);
        IOLog("A14 sleep: test, start over=%x\n", unsigned(root->setProperties(done)));
        done->release();
    }
    IOSleep(2000);
    root->receivePowerNotification(kIOPMSleepNow);
}

A14_RARE void watch(void *, wait_result_t) {
    uint32_t test = 0;
    PE_parse_boot_argn("a14-sleep-test", &test, sizeof test);
    open(test);
    wake.limit = test * 1000 / kTickMs;
    IOPMrootDomain *root = nullptr;
    IONotifier *told = nullptr, *first = nullptr;
    int refused = -1;
    // macOS may sleep once ArmCpu has taken the board, so that comes last, and only when something can end the sleep.
    for (uint32_t i = 0; i < 240 && refused && (test || (lidPin && keyPin)); ++i) {
        root = IOService::getPMRootDomain();
        if (root && !first) first = registerPrioritySleepWakeInterest(capability, nullptr, nullptr);
        if (root && !told) told = registerSleepWakeInterest(sleepWake, nullptr, nullptr);
        if (told && first) refused = armcpu_sleep_register(&board);
        if (refused) IOSleep(250);
    }
    IOLog("A14 sleep: %s, pins=%u registration=%d screen=%u\n", refused ? "NOT ready" : "ready", unsigned(lidPin && keyPin), refused,
          unsigned(screen != nullptr));
    if (refused) thread_terminate(current_thread());
    armdt_platform_clock_register(readClock, setClock);
    for (uint32_t passes = 0;; ++passes) {
        if (void *ref = __atomic_exchange_n(&saveFor, static_cast<void *>(nullptr), __ATOMIC_ACQUIRE)) {
            save();
            acknowledgeSleepWakeNotification(ref);
        }
        const auto message = lidPin ? lid.step(low(lidPin)) : a14::LidWatch::None;
        if (message) {
            IOLog("A14 sleep: lid %s\n", lid.closed ? "closed" : "open");
            // An open lid counts as the user's input, which turns the screen on.
            root->receivePowerNotification(lid.closed ? uint32_t(kIOPMClamshellClosed) : kIOPMClamshellOpened | kAsUserInput);
        }
        if (test && passes == 300) sleepNow(root);
        IOSleep(200);
    }
}
}  // namespace

extern "C" A14_RARE void a14_sleep_probe(void)
{
    thread_t thread = nullptr;
    if (kernel_thread_start(watch, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
