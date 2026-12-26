// SPDX-License-Identifier: BSD-2-Clause-Patent
// The panel's brightness for macOS (boot argument a14-backlight: 1 on, 2 only read the panel's registers and log them, 0 off). A14DpAux.h
// talks to the panel. The service is adapted from UniXNU-sheng AppleARMBacklight.cpp, whose notes say what CoreBrightness needs:
// - It looks for backlight-control = true on a service that conforms to AppleARMBacklight, a class of Apple's own driver, which has no
//   device here. A second class of that name panics the kernel, so getMetaClass answers with Apple's.
// - NativeSandboxGrantProcess lets its processes set the properties (UniXNU patch zzwb-native-sandbox-grant-set-properties).
// - It sends brightness-nits, signed 16.16, and does the fades itself.
// This panel is an OLED: a black picture is dark. So its light is never turned off, and the least brightness stays readable.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include "A14DpAux.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

extern kmod_info_t g_kernel_kmod_info;
extern "C" void a14_backlight_static_init(void) __asm__("__GLOBAL__sub_I_A14Backlight.cpp");
extern "C" bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
extern "C" bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);

namespace {
constexpr uint32_t kController = 0x0aea0000;                         // mdss_dp3
// The display clock controller: the display's power switch (top bit set: on), and the branches of the bus clock and of the
// controller's AUX clock (top bit set: stopped).
constexpr uint32_t kPower = 0x0af09000, kClocks = 0x0af08000, kBus = 0xa8, kAuxClock = 0xa0;

struct Io {
    volatile uint32_t *base = nullptr;
    uint32_t faults = 0;
    uint32_t read(uint32_t reg) {
        uint32_t value = 0;
        uint64_t esr = 0;
        if (faults || !yoga_safe_mmio_rd32(base + reg / 4, &value, &esr)) { ++faults; return 0; }
        return value;
    }
    void write(uint32_t reg, uint32_t value) {
        uint64_t esr = 0;
        if (faults || !yoga_safe_mmio_wr32(base + reg / 4, value, &esr)) ++faults;
    }
    void delay(unsigned us) { if (us < 500) IODelay(us); else IOSleep((us + 999) / 1000); }
    bool faulted() const { return faults != 0; }
};

A14_RARE volatile uint32_t *mapPage(uint32_t address)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(address & ~0xfffu, 0x1000);
    IOMemoryMap *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    // Mapped for the life of the kernel.
    return mapping ? reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress()) + (address & 0xfff) / 4 : nullptr;
}

// constinit: this file's initializers run in the middle of setup(), and must leave these alone.
constinit Io panelIo;
constinit a14::DpAux<Io> panelAux(panelIo);
constinit a14::PanelBrightness<Io> panel(panelAux);
const OSMetaClass *appleClass;
}  // namespace

class A14Backlight : public IOService {
    OSDeclareDefaultStructors(A14Backlight)
    static constexpr uint32_t kStepMs = 16, kNew = 1u << 31;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    uint32_t request = 0;                      // the newest level asked for, with kNew until the work loop has it
    uint32_t requests = 0, writes = 0, failed = 0, fadeMs = 0;
    uint32_t from = 0, goal = 0;
    uint64_t begun = 0;

    static uint64_t nowMs() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000000;
    }
    // On the work loop, which is the only user of the panel's channel after the start.
    static void step(OSObject *owner, IOTimerEventSource *sender) {
        A14Backlight *self = static_cast<A14Backlight *>(owner);   // OSDynamicCast would ask getMetaClass
        const uint32_t asked = __atomic_exchange_n(&self->request, 0u, __ATOMIC_ACQUIRE);
        if (asked & kNew) {
            self->from = panel.level;
            self->goal = asked & ~kNew;
            self->begun = nowMs();
        }
        const uint32_t period = __atomic_load_n(&self->fadeMs, __ATOMIC_RELAXED);
        const uint64_t passed = nowMs() - self->begun;
        const uint32_t next = passed >= period ? self->goal
            : uint32_t(int64_t(self->from) + (int64_t(self->goal) - int64_t(self->from)) * int64_t(passed) / int64_t(period));
        bool well = true;
        if (next != panel.level) {
            well = panel.set(next);
            ++(well ? self->writes : self->failed);
        }
        if (self->writes + self->failed == 1 || (!well && self->failed < 8))
            IOLog("A14 backlight: level %u of %u ok=%u after %u requests, events=%x retries=%u faults=%u\n", next, panel.most, unsigned(well),
                  self->requests, panelAux.last, panelAux.failures, panelIo.faults);
        // After an error the next request tries again.
        if (well && next != self->goal) sender->setTimeoutMS(kStepMs);
    }
    void number(OSDictionary *dictionary, const char *key, uint32_t value) {
        OSNumber *object = OSNumber::withNumber(value, 32);
        if (object && dictionary) dictionary->setObject(key, object);
        OSSafeReleaseNULL(object);
    }
    void range(OSDictionary *parameters, const char *key, uint32_t least, uint32_t most, uint32_t value) {
        OSDictionary *entry = OSDictionary::withCapacity(3);
        if (entry) {
            number(entry, "min", least);
            number(entry, "max", most);
            number(entry, "value", value);
            parameters->setObject(key, entry);
        }
        OSSafeReleaseNULL(entry);
    }
    void publish(uint32_t level) {
        OSDictionary *parameters = OSDictionary::withCapacity(2);
        if (!parameters) return;
        range(parameters, "brightness", 0, panel.most, level);
        range(parameters, "BrightnessMilliNits", a14::Nits::kLeast * 1000, a14::Nits::kMost * 1000, a14::Nits::milli(level, panel.most));
        setProperty("IODisplayParameters", parameters);
        parameters->release();
    }
    void bytes(const char *key, const void *data, uint32_t length) {
        OSData *object = OSData::withBytes(data, length);
        if (object) setProperty(key, object);
        OSSafeReleaseNULL(object);
    }
    // LmaxProduct is read as 4 bytes of 16.16, the other two as plain numbers of nits.
    A14_RARE void publishScale() {
        const int32_t (&table)[17] = a14::Nits::kTable;
        const uint32_t least = uint32_t(table[0]), middle = uint32_t(table[8]), most = uint32_t(table[16]);
        bytes("backlight-marketing-table", table, sizeof table);
        bytes("LmaxProduct", &table[16], sizeof table[16]);
        setProperty("LminProduct", least >> 16, 32);
        setProperty("LmidProduct", middle >> 16, 32);
        OSDictionary *calibration = OSDictionary::withCapacity(6);
        number(calibration, "lMinProduct", least);
        number(calibration, "lMidProduct", middle);
        number(calibration, "lMaxProduct", most);
        number(calibration, "lMinPanel", least);
        number(calibration, "lMidPanel", middle);
        number(calibration, "lMaxPanel", most);
        if (calibration) setProperty("backlight-calibration-parameters", calibration);
        OSSafeReleaseNULL(calibration);
    }

public:
    A14_RARE bool begin() {
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, &A14Backlight::step);
        if (!loop || !timer || loop->addEventSource(timer) != kIOReturnSuccess) return false;
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        const OSMetaClass *found = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        IOLog("A14 backlight: Apple's class found=%u\n", unsigned(found != nullptr));
        // Without the class, backlight-control alone would make WindowServer wait for a server that never starts (sheng int-236).
        if (!found) return false;
        setProperty("NativeSandboxGrantProcess", "WindowServer,corebrightnessd");
        setProperty("backlight-control", true);
        const uint8_t force = 1;
        bytes("force-brightness-control", &force, sizeof force);
        publishScale();
        publish(panel.level);
        __atomic_store_n(&appleClass, found, __ATOMIC_RELEASE);
        registerService();
        return true;
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
        if (!dictionary) return kIOReturnBadArgument;
        OSNumber *nits = OSDynamicCast(OSNumber, dictionary->getObject("brightness-nits"));
        OSNumber *plain = OSDynamicCast(OSNumber, dictionary->getObject("brightness"));
        uint32_t level = 0, period = 0;
        if (nits) level = a14::Nits::toLevel(int32_t(nits->unsigned32BitValue()), panel.most);
        else if (plain) {
            const uint32_t least = a14::Nits::leastLevel(panel.most);
            const int32_t asked = int32_t(plain->unsigned32BitValue());
            level = asked < int32_t(least) ? least : uint32_t(asked) > panel.most ? panel.most : uint32_t(asked);
            // 16.16 seconds.
            OSNumber *fade = OSDynamicCast(OSNumber, dictionary->getObject("FadePeriod"));
            const uint64_t ms = fade ? uint64_t(fade->unsigned32BitValue()) * 1000 >> 16 : 0;
            period = ms > 2000 ? 2000 : uint32_t(ms);
        } else return kIOReturnSuccess;
        __atomic_fetch_add(&requests, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&fadeMs, period, __ATOMIC_RELAXED);
        // The caller never waits for the panel. A newer level replaces one that the work loop has not taken.
        __atomic_store_n(&request, level | kNew, __ATOMIC_RELEASE);
        timer->setTimeoutUS(1);
        publish(level);
        return kIOReturnSuccess;
    }
};

// OSDefineMetaClassAndStructors(A14Backlight, IOService), but for getMetaClass.
A14Backlight::MetaClass A14Backlight::gMetaClass;
const OSMetaClass * const A14Backlight::metaClass = &A14Backlight::gMetaClass;
const OSMetaClass * const A14Backlight::superClass = &IOService::gMetaClass;
A14Backlight::A14Backlight(const OSMetaClass *meta) : IOService(meta) {}
A14Backlight::~A14Backlight() {}
const OSMetaClass *A14Backlight::getMetaClass() const
{
    const OSMetaClass *apple = __atomic_load_n(&appleClass, __ATOMIC_ACQUIRE);
    return apple ? apple : &gMetaClass;
}
OSMetaClassConstructorInit(A14Backlight, IOService, )
OSDefineDefaultStructors(A14Backlight, IOService)

A14_RARE static void setup(void *mode, wait_result_t)
{
    // After the desktop's own start, so that a fault here cannot cost the picture.
    IOSleep(12000);
    Io power, clocks;
    power.base = mapPage(kPower);
    clocks.base = mapPage(kClocks);
    panelIo.base = mapPage(kController);
    const bool mapped = power.base && clocks.base && panelIo.base;
    const uint32_t on = mapped ? power.read(0) : 0;
    const bool powered = !power.faulted() && on >> 31;
    const uint32_t bus = powered ? clocks.read(kBus) : ~0u, branch = powered ? clocks.read(kAuxClock) : ~0u;
    // A register of a block without power or clock stops the whole machine.
    if (!powered || clocks.faulted() || bus >> 31 || branch >> 31) {
        IOLog("A14 backlight: power=%x bus=%x AUX clock=%x faults=%u, not started\n", on, bus, branch, power.faults + clocks.faults);
        thread_terminate(current_thread());
    }
    const uint32_t control = panelAux.control();
    panelAux.prepare();
    const bool opened = panel.open();
    IOLog("A14 backlight: panel open=%u %s caps=%02x %02x %02x %02x mode=%02x bits=%u (%u to %u) level=%u of %u clock=%x aux=%x events=%x "
          "retries=%u faults=%u\n", unsigned(opened), panel.problem, panel.caps[0], panel.caps[1], panel.caps[2], panel.caps[3], panel.mode,
          panel.bits[0], panel.bits[1], panel.bits[2], panel.level, panel.most, branch, control, panelAux.last, panelAux.failures, panelIo.faults);
    if (opened && uintptr_t(mode) == 1) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        OSReturn rc = kOSReturnError;
        if (handle) {
            a14_backlight_static_init();
            rc = OSMetaClass::postModLoad(handle);
        }
        A14Backlight *service = rc == kOSReturnSuccess ? new A14Backlight : nullptr;
        const bool started = service && service->init() && service->attach(IOService::getPlatform()) && service->begin();
        IOLog("A14 backlight: registration=%x started=%u\n", unsigned(rc), unsigned(started));
        // The registry keeps the service. One that did not start has published nothing and is left alone.
    }
    thread_terminate(current_thread());
}

extern "C" A14_RARE void a14_backlight_probe(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("a14-backlight", &mode, sizeof mode) || mode < 1 || mode > 2) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(setup, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
