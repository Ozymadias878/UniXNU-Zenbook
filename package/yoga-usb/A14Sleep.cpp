// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sleep and wake. macOS sleeps as on a Mac: programs and drivers are told, the other cores go off (PSCI CPU_OFF), and the first core waits
// in ArmCpu's platform sleep (patches/armcpu/a14-platform-sleep.patch). Every device keeps its power, above all the USB drive that macOS
// runs from, so nothing has to be started again. Adapted from UniXNU-sheng ShengSleep.cpp, but for the wake: no interrupt of the lid or
// the keyboard is set up on the A14, so the waiting core looks at both lines ten times a second, and at the
//   power button forty times.
// - Before the sleep, everything macOS has written goes to the drive, and then the log.
// - The panel is an OLED, so the last core paints it black. After the wake a grey mark at the top left says that the core came back;
//   WindowServer's first picture covers both.
// - The lid is a hall sensor on GPIO 92, low when closed. The keyboard holds GPIO 67 low while a key press waits to be read,
//   and the touchpad does the same with GPIO 3.
// - The power button is read from its PMIC (A14PowerButton.cpp).
// - USB mice and keyboards are suspended, and their ports show when one asks for the wake (A14Ports.cpp).
// What else can go off is in A14Rest.h. It is off by default: "sysctl kern.a14_rest=N" in Terminal, a sum of 1 the internal drive and
// its link while nobody reads it (A14Nvme.cpp), 2 the picture stream to the panel in a sleep, 4 the unused parts of the chip, from the next
// sleep on, 8 the last core's whole cluster in a sleep and the GPU at its lowest clock, 16 the GPU off in a sleep,
// 32 the link to an HDMI screen in a sleep (A14Hdmi.cpp). The USB drive keeps the choice. A sleep that never came back sets it to 0 at the next start.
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
#include <sys/sysctl.h>
#include "A14Rest.h"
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
void a14_power_button_sleep(bool over);        // A14PowerButton.cpp
bool a14_power_button_wakes(void);
void a14_power_button_going(bool going);
void a14_power_button_tell(bool byButton);
void a14_power_button_probe(void);
extern volatile uint64_t a14_asleep_ticks;     // YogaUsbTransport.cpp: its clock stands still in a sleep
void a14_cpu_power_sleep(bool sleeping);        // A14CpuPower.cpp
void a14_power_asleep(bool asleep);             // the same, from a thread: what takes time
void a14_gpu_off(void);                         // YogaAdrenoRuntime.cpp, both on the last core
void a14_gpu_on(void);
bool a14_gpu_back(void);                        // from a thread, after them; false when it did not come back
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
volatile uint32_t a14_rest_ways;                // for A14Nvme.cpp
void a14_hdmi_sleep(bool sleeping);             // A14Hdmi.cpp: off, or on again if it was off for a sleep
void a14_camera_asleep(void);                   // A14Camera.cpp: an app's camera run ends before the sleep
void sheng_wifi_sleep_radio(int sleeping) __attribute__((weak));   // WifiNet.cpp: off, or on again if it was off for a sleep
}

namespace {
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kLidPin = 92, kKeyPin = 67, kTouchPin = 3, kTickMs = 100, kButtonMs = 25, kSaveSeconds = 30;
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

// ---- What else goes off (A14Rest.h) ----

constexpr uint32_t kWaysAt = 36, kSleepAt = 37, kDriveAt = 38;     // bytes in the header of a14-adsp.bin (A14Adsp.h); the last is A14Nvme.cpp's
constexpr uint32_t kFresh = 1u << 8;
struct Blocks {
    static constexpr uint32_t kBase[4] = {0x0af00000, 0x0ae3a000, 0x0aea0000, a14::kGcc}, kBytes[4] = {0xa000, 0x1000, 0x1000, 0xb0000};
    volatile uint32_t *at[4];
    volatile uint32_t *find(uint32_t address) const {
        for (unsigned i = 0; i < 4; ++i) if (address - kBase[i] < kBytes[i] && at[i]) return at[i] + (address - kBase[i]) / 4;
        return nullptr;
    }
    // Without a mapping, or after a fault, all is read as off.
    A14_RARE uint32_t read(uint32_t address) const {
        uint32_t value = 0;
        uint64_t esr = 0;
        auto *reg = find(address);
        return reg && yoga_safe_mmio_rd32(reg, &value, &esr) ? value : 0;
    }
    A14_RARE void write(uint32_t address, uint32_t value) const {
        uint64_t esr = 0;
        if (auto *reg = find(address)) (void)yoga_safe_mmio_wr32(reg, value, &esr);
    }
    void delay(uint32_t us) const { IODelay(us); }
};
constinit Blocks blocks = {};
constinit a14::PanelStream<Blocks> stream(blocks);
uint32_t napAsked;                                      // seconds, until the watch thread has started that sleep
bool napping;
uint32_t waysAsked;                                     // with kFresh until the drive has it
bool testing;                                           // a14-sleep-test
bool marked, sleepOver;                                 // the drive says that a sleep has begun; it is over

const char *causeName() {
    return cause == a14::WakeWatch::Lid ? "A14 lid" : cause == a14::WakeWatch::Key ? "A14 key" :
        cause == a14::WakeWatch::Touch ? "A14 touchpad" :
        cause == a14::WakeWatch::Usb ? "A14 USB" : cause == a14::WakeWatch::Button ? "A14 power button" : "A14 timer";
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
    a14_power_button_sleep(false);
    for (uint64_t i = 0; screen && i < screenBytes / 4; ++i) screen[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if (a14_rest_ways & a14::kRestStream) (void)stream.stop();
    if (a14_rest_ways & a14::kRestGpu) a14_gpu_off();
    a14_cpu_power_sleep(true);                          // the lowest speed, once the screen is black
    sleptAt = counter();
    a14_heat_asleep(true);
}
// Every 25 ms, because a tap of the power button is shorter than 100. All else keeps its ten looks a second.
int tick() {
    static uint32_t passes;
    const bool button = a14_power_button_wakes();
    if (++passes % (kTickMs / kButtonMs) && !button) return 0;
    a14_heat_asleep(false);
    cause = wake.step(low(lidPin), low(keyPin), low(touchPin), a14_ports_waking(), button);
    return cause != a14::WakeWatch::Nothing;
}
void restore() {
    a14_power_button_sleep(true);
    a14_cpu_power_sleep(false);
    a14_gpu_on();                                       // both only what prepare() has stopped
    stream.start();
    a14_asleep_ticks = a14_asleep_ticks + (counter() - sleptAt);
    for (uint32_t y = 0; screen && y < 8; ++y)
        for (uint32_t x = 0; x < 64; ++x) screen[y * screenRow / 4 + x] = 0x404040;
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&woke, true, __ATOMIC_RELEASE);
}
const armcpu_sleep_board board = {prepare, nullptr, restore, nullptr, 0, tick, kButtonMs};

// XNU asks at the wake how late it is, and says when the time is set.
int readClock(uint64_t *seconds) { return wall.seconds(counter(), counterHz(), seconds) ? 0 : 1; }
void setClock(uint64_t seconds) {
    wall.counter = counter();
    wall.microseconds = seconds * 1000000;
}

// ---- In threads ----

A14_RARE void radio(bool sleeping) { if (sheng_wifi_sleep_radio) sheng_wifi_sleep_radio(sleeping); }
int choose(struct sysctl_oid *oid, void *, int, struct sysctl_req *request) {
    int value = int(a14_rest_ways);
    const int error = sysctl_handle_int(oid, &value, 0, request);
    if (error || !request->newptr) return error;
    if (value < 0 || uint32_t(value) > a14::kRestAll) return EINVAL;
    __atomic_store_n(&waysAsked, uint32_t(value) | kFresh, __ATOMIC_RELEASE);     // the watch thread takes it
    return 0;
}
struct sysctl_oid choice = SYSCTL_STRUCT_INIT(_kern, OID_AUTO, a14_rest, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, choose, "I", "");

// "sysctl kern.a14_nap=N": sleep now and wake after N seconds, to measure what a sleep takes with nobody there. A key ends it earlier.
int nap(struct sysctl_oid *oid, void *, int, struct sysctl_req *request) {
    int value = int(napAsked);
    const int error = sysctl_handle_int(oid, &value, 0, request);
    if (error || !request->newptr) return error;
    if (value < 10 || value > 3600) return EINVAL;
    __atomic_store_n(&napAsked, uint32_t(value), __ATOMIC_RELEASE);
    return 0;
}
struct sysctl_oid napChoice = SYSCTL_STRUCT_INIT(_kern, OID_AUTO, a14_nap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0, nap, "I", "");

// What the drive says at the start, once it answers.
A14_RARE void readWays() {
    int ways = -1;
    for (uint32_t i = 0; i < 150 && ways < 0; ++i) {
        if (i) IOSleep(200);
        ways = a14_drive_mark(kWaysAt, -1);
    }
    const int asleep = ways < 0 ? -1 : a14_drive_mark(kSleepAt, -1), drive = ways < 0 ? -1 : a14_drive_mark(kDriveAt, -1);
    uint32_t use = ways > 0 && uint32_t(ways) <= a14::kRestAll ? uint32_t(ways) : 0;
    if (asleep) use = 0;
    if (drive) use &= ~a14::kRestDrive;
    if (asleep > 0) (void)a14_drive_mark(kSleepAt, 0);
    if (drive > 0) (void)a14_drive_mark(kDriveAt, 0);
    if (ways >= 0 && uint32_t(ways) != use) (void)a14_drive_mark(kWaysAt, int(use));
    a14_rest_ways = use;
    sysctl_register_oid(&choice);
    sysctl_register_oid(&napChoice);
    IOLog("A14 rest: ways=%d a sleep without an end=%d a drive without an end=%d, in use=%u\n", ways, asleep, drive, use);
    IOLog("A14 rest: power on for");
    for (uint32_t at : a14::kGccDomains) if (const uint32_t is = blocks.read(a14::kGcc + at); is >> 31) IOLog(" %x%s", at, is & 1 ? "-" : "");
    IOLog("\n");
}
A14_RARE void keepWays() {
    if (const uint32_t asked = __atomic_exchange_n(&waysAsked, 0u, __ATOMIC_ACQUIRE)) {
        a14_rest_ways = asked & a14::kRestAll;
        IOLog("A14 rest: now %u, kept=%d\n", a14_rest_ways, a14_drive_mark(kWaysAt, int(a14_rest_ways)));
    }
    if (marked && __atomic_exchange_n(&sleepOver, false, __ATOMIC_ACQUIRE)) marked = a14_drive_mark(kSleepAt, 0) != 0;
}
A14_RARE void partsOff() {
    IOLog("A14 rest: off (clocks, and 16 for the power):");
    for (const a14::UnusedPart &part : a14::kUnusedParts) IOLog(" %s=%u", part.name, a14::partOff(blocks, part));
    IOLog("\n");
}

A14_RARE void save() {
    radio(true);
    a14_camera_asleep();
    if (a14_rest_ways & ~a14::kRestDrive) {
        __atomic_store_n(&sleepOver, false, __ATOMIC_RELEASE);
        // Without the mark on the drive a sleep that hangs would come again after each start.
        marked = a14_drive_mark(kSleepAt, 1) == 1;
        if (!marked) a14_rest_ways = a14_rest_ways & a14::kRestDrive;
        else if (a14_rest_ways & a14::kRestParts) partsOff();
    }
    if (a14_rest_ways & a14::kRestHdmi || testing) a14_hdmi_sleep(true);
    a14_power_asleep(true);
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
    a14_power_button_tell(cause == a14::WakeWatch::Button);
    if (stream.last) IOLog("A14 rest: picture stream=%u (2 as before, 3 after a reset, 4 dark)\n", unsigned(stream.last));
    // Not again then. The watch thread writes that to the drive.
    if (!a14_gpu_back()) __atomic_store_n(&waysAsked, (a14_rest_ways & ~a14::kRestGpu) | kFresh, __ATOMIC_RELEASE);
    if (!cause) return;
    a14_power_asleep(false);
    radio(false);
    a14_hdmi_sleep(false);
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
        a14_power_button_going(true);
        auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
        note->returnValue = kSaveSeconds * 1000000;     // at most; the watch thread answers when it has saved
        __atomic_store_n(&saveFor, note->powerRef, __ATOMIC_RELEASE);
    }
    // Also when the sleep did not happen.
    if (message == kIOMessageSystemHasPoweredOn) {
        a14_power_button_going(false);
        a14_power_asleep(false);
        radio(false);
        a14_hdmi_sleep(false);
        a14_keyboard_light_asleep(false);
        __atomic_store_n(&sleepOver, true, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&napping, false, __ATOMIC_ACQ_REL)) wake.limit = 0;     // the next sleep has no end of its own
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
    for (unsigned i = 0; i < 4 && !test; ++i) {
        IODeviceMemory *memory = IODeviceMemory::withRange(Blocks::kBase[i], Blocks::kBytes[i]);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        blocks.at[i] = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
    }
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

A14_RARE void napNow(IOPMrootDomain *root, uint32_t seconds) {
    IOLog("A14 sleep: a nap of %u s, kern.a14_rest=%u\n", seconds, a14_rest_ways);
    wake.limit = seconds * 1000 / kTickMs;
    __atomic_store_n(&napping, true, __ATOMIC_RELEASE);
    root->receivePowerNotification(kIOPMSleepNow);
}
A14_RARE void sleepNow(IOPMrootDomain *root, uint32_t seconds) {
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
    napNow(root, seconds);
}

A14_RARE void watch(void *, wait_result_t) {
    uint32_t test = 0;
    PE_parse_boot_argn("a14-sleep-test", &test, sizeof test);
    testing = test != 0;
    open(test);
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
    if (!test) readWays();
    a14_power_button_probe();                           // only when something can end a sleep
    for (uint32_t passes = 0;; ++passes) {
        if (void *ref = __atomic_exchange_n(&saveFor, static_cast<void *>(nullptr), __ATOMIC_ACQUIRE)) {
            save();
            acknowledgeSleepWakeNotification(ref);
        }
        keepWays();
        const auto message = lidPin ? lid.step(low(lidPin)) : a14::LidWatch::None;
        if (message) {
            IOLog("A14 sleep: lid %s\n", lid.closed ? "closed" : "open");
            // An open lid counts as the user's input, which turns the screen on.
            root->receivePowerNotification(lid.closed ? uint32_t(kIOPMClamshellClosed) : kIOPMClamshellOpened | kAsUserInput);
        }
        if (test && passes == 300) sleepNow(root, test);
        if (const uint32_t seconds = __atomic_exchange_n(&napAsked, 0u, __ATOMIC_ACQUIRE)) napNow(root, seconds);
        IOSleep(200);
    }
}
}  // namespace

extern "C" A14_RARE void a14_sleep_probe(void)
{
    thread_t thread = nullptr;
    if (kernel_thread_start(watch, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
