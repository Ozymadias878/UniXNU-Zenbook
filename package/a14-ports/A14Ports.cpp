// SPDX-License-Identifier: GPL-2.0-only
// The USB-A port and the second USB-C port, on macOS's own USB software: this supplies what a Mac's own subclass of AppleUSBXHCI does, the
// registers, the interrupt and the power. The class and the power of the ports are adapted from UniXNU QcomDwc3.cpp and UniXNU-caihong
// PadUsbDwc3.cpp. The drive that macOS runs from stays with YogaUsbTransport.cpp.
#include "OriginalUsbXhciABI.h"
#include "A14UsbFast.h"
#include "../yoga-usb/A14HidI2c.h"
#include "../yoga-usb/A14Rpmh.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void a14_ports_static_init(void) __asm__("__GLOBAL__sub_I_A14Ports.cpp");
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
}

// What macOS's driver sees of a controller: the block of registers and one interrupt.
class A14UsbNub final : public IOService {
    OSDeclareDefaultStructors(A14UsbNub)
    IOInterruptAction action;
    OSObject *owner;
    void *context;
    bool attached;
    static void fired(void *self) {
        auto *nub = static_cast<A14UsbNub *>(self);
        if (const IOInterruptAction call = __atomic_load_n(&nub->action, __ATOMIC_ACQUIRE)) call(nub->owner, nub->context, nub, 0);
        else armcpu_spi_mask(nub->line, true);
    }
public:
    uint32_t line;
    IOReturn getInterruptType(int source, int *type) override {
        if (source || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    // macOS's driver takes the interrupt when it starts, gives it back, and takes it again each time the controller goes on.
    IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) override {
        if (source || !handler) return kIOReturnNoInterrupt;
        if (action) return kIOReturnNoResources;
        owner = target;
        context = refcon;
        __atomic_store_n(&action, handler, __ATOMIC_RELEASE);
        if (!attached) {
            const int result = armcpu_spi_attach(line, false, fired, this, nullptr, nullptr);
            IOLog("A14 ports: interrupt=%u attached=%d\n", line, result);
            attached = !result;
        }
        armcpu_spi_mask(line, true);
        if (!attached) action = nullptr;
        return attached ? kIOReturnSuccess : kIOReturnNoResources;
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source) return kIOReturnNoInterrupt;
        armcpu_spi_mask(line, true);
        action = nullptr;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (!source) armcpu_spi_mask(line, false);
        return source ? kIOReturnNoInterrupt : kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int source) override {
        if (!source) armcpu_spi_mask(line, true);
        return source ? kIOReturnNoInterrupt : kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(A14UsbNub, IOService)

extern "C" { uint32_t a14_ports_dock; }                  // a USB device was seen on the second USB-C port, for A14Audio.cpp
extern "C" { volatile uint32_t a14_usb_looks; }          // how often the timer below ran, for the log of A14CpuPower.cpp

// AppleUSBXHCI::hardwareException: stops the controller, after which macOS's driver resets it and looks at every port again.
void a14UsbException(AppleUSBXHCI *controller, uint32_t reason);

class A14Xhci final : public AppleUSBXHCI {
    OSDeclareDefaultStructors(A14Xhci)
    IOTimerEventSource *timer;
    IOFilterInterruptEventSource *stream;
    uint64_t active, window;            // the last transfer, and how long after it every look comes soon
    static volatile uint32_t *at(void *base, uint32_t offset) {
        return reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
    }
    uint64_t place(uint32_t ring) const {
        const volatile uint32_t *reg = registers + ((registers[6] & ~31u) + 0x20 + 0x20 * ring) / 4 + 6;
        const uint64_t low = reg[0];
        return (low | uint64_t(reg[1]) << 32) & ~15ull;
    }
    // macOS's driver puts its events on three rings, each with an interrupt of its own, and will not start with fewer. The laptop has a line
    // for the first ring only (macOS uses it for the ports), so a timer looks at the other two, as in QcomDwc3.cpp.
    static void look(OSObject *object, IOTimerEventSource *source) {
        auto *self = static_cast<A14Xhci *>(object);
        if (self->isInactive()) return;
        __atomic_fetch_add(&a14_usb_looks, 1u, __ATOMIC_RELAXED);
        if (__atomic_exchange_n(&self->restart, false, __ATOMIC_ACQ_REL)) a14UsbException(self, 0x40);    // "command failure"
        // Run without halt or suspend. IOKit's power state says nothing here, it stays 0 without IOKit's power management.
        const volatile uint32_t *op = self->registers + (self->registers[0] & 0xff) / 4;
        if ((op[0] & 1) && !(op[1] & 1)) {
            const uint64_t before = place2(self);
            const uint64_t at = self->place(2);
            streamFilter(self, self->stream);
            const uint32_t read = uint32_t(self->place(2) - at) / 16 % 1024;      // the ring holds 1024
            self->streamEvents += read;
            if (read > self->streamMost) self->streamMost = read;
            streamed(self, self->stream, 0);
            for (unsigned i = 0; i < 16; ++i) {
                const uint64_t from = self->place(1);
                self->ioInterrupt(nullptr, 0);
                if (self->place(1) == from) break;
            }
            if (place2(self) != before) __atomic_store_n(&self->active, mach_absolute_time(), __ATOMIC_RELAXED);
        }
        uint64_t since = 0;
        const uint64_t last = __atomic_load_n(&self->active, __ATOMIC_ACQUIRE);
        absolutetime_to_nanoseconds(mach_absolute_time() - last, &since);
        source->setTimeoutUS(a14::lookAgainUs(since / 1000, self->used));
        // A transfer that began just now set its own time, which the line above replaced.
        if (__atomic_load_n(&self->active, __ATOMIC_ACQUIRE) != last) source->setTimeoutUS(a14::kSoonUs);
    }
    // The ring of the isochronous transfers (cameras, sound) is only read in the filter, which marks what is done; the action then hands that to
    // whoever waits. When the filter ran for a millisecond it calls the action through its source, which here has no interrupt of its own.
    static bool streamFilter(OSObject *object, IOFilterInterruptEventSource *source) {
        return static_cast<A14Xhci *>(object)->isochronousFilterInterrupt(source);
    }
    static void streamed(OSObject *object, IOInterruptEventSource *source, int count) {
        static_cast<A14Xhci *>(object)->isochronousInterrupt(source, count);
    }
    static uint64_t place2(const A14Xhci *self) { return self->place(1) ^ self->place(2) << 1; }
public:
    volatile uint32_t *registers;
    bool lowFirst;          // the emulator's controller takes the halves of a 64-bit register the other way round
    bool used;              // something is plugged in
    uint32_t streamEvents, streamMost;      // read from the ring of the isochronous transfers, in all and at most in one look, for the log
    bool restart;           // asks the timer for a new start of the controller
    // What macOS's driver writes to the log: bit 0 (its default) faults, 1 errors, 2 the result of each command, 3 the steps of adding a device.
    // On for good: these are lines per device and per failure, not per transfer, and the first transfer that fails is what has to be read.
    void explain() {
        const auto set = [](void *object, uint32_t offset, uint32_t bits) {
            *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(object) + offset) |= bits;
        };
        set(this, 0x534, 1u << 1 | 1u << 3);
        if (void *commands = *reinterpret_cast<void **>(reinterpret_cast<uint8_t *>(this) + 0xf48)) set(commands, 0x1860, 1u << 1 | 1u << 2);
    }
    bool start(IOService *provider) override {
        if (!AppleUSBXHCI::start(provider)) return false;
        nanoseconds_to_absolutetime(a14::kAtFirstUs * 1000ull, &window);
        IOWorkLoop *loop = getWorkLoop();
        stream = IOFilterInterruptEventSource::filterInterruptEventSource(this, streamed, streamFilter, nullptr);
        timer = IOTimerEventSource::timerEventSource(this, look);
        if (!loop || !stream || !timer || loop->addEventSource(stream) != kIOReturnSuccess || loop->addEventSource(timer) != kIOReturnSuccess) {
            dropSources();
            AppleUSBXHCI::stop(provider);
            return false;
        }
        stream->enable();
        timer->setTimeoutUS(4000);
        return true;
    }
    void dropSources() {
        if (timer) timer->cancelTimeout();
        IOEventSource *const sources[] = {timer, stream};
        for (IOEventSource *source : sources) {
            if (!source) continue;
            if (IOWorkLoop *loop = source->getWorkLoop()) loop->removeEventSource(source);
            source->release();
        }
        timer = nullptr;
        stream = nullptr;
    }
    void stop(IOService *provider) override {
        dropSources();
        AppleUSBXHCI::stop(provider);
    }
    IOReturn ringDoorbell(uint32_t slot, uint32_t target) override {
        const IOReturn result = AppleUSBXHCI::ringDoorbell(slot, target);
        const uint64_t now = mach_absolute_time();
        const bool idle = now - __atomic_exchange_n(&active, now, __ATOMIC_RELAXED) >= window;
        if (idle && timer) timer->setTimeoutUS(a14::kSoonUs);
        return result;
    }
    // In a system sleep the controller goes to its state 2: it runs on without interrupts, and its ports are suspended (U3) with their devices, which
    // can then ask for the wake (a14_ports_waking). Of itself it takes state 1, stops, and every device is lost: only a controller that says it
    // can sleep may do better, as Apple's subclasses do. It has to say so (kUSBSleepSupported, in publish) before its ports start.
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags domain) override {
        const unsigned long state = AppleUSBXHCI::maxCapabilityForDomainState(domain);
        return domain == kIOPMSleep && state == 1 ? 2 : state;
    }
    uint32_t XHCI_DESIRED_POWER() override { return 3; }    // on: an idle port must not switch the controller off
    uint32_t XHCI_READ32(void *base, uint32_t offset) override { return *at(base, offset); }
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *reg = at(base, offset);
        const uint64_t low = reg[0];
        return low | uint64_t(reg[1]) << 32;
    }
    // As dwc3/host.c asks for (write-64-hi-lo-quirk): two writes, the upper half first.
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *reg = at(base, offset);
        reg[!lowFirst] = uint32_t(value >> (lowFirst ? 0 : 32));
        __asm__ volatile("dsb sy" ::: "memory");
        reg[lowFirst] = uint32_t(value >> (lowFirst ? 32 : 0));
        __asm__ volatile("dsb sy" ::: "memory");
    }
};
OSDefineMetaClassAndStructors(A14Xhci, AppleUSBXHCI)

namespace {

#define A14_RARE __attribute__((noinline, cold, minsize))

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    uint32_t start = 0, bytes = 0;
    A14_RARE bool open(uint64_t address, uint32_t length) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, length);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        start = uint32_t(address);
        bytes = length;
        return base != nullptr;
    }
    ~Window() { OSSafeReleaseNULL(map); }
    A14_RARE uint32_t read(uint32_t reg) const {
        uint32_t value = 0;
        if (reg < bytes) (void)yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr);
        return value;
    }
    A14_RARE void write(uint32_t reg, uint32_t value) const { if (reg < bytes) (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr); }
};

// Physical addresses for A14UsbPower.h.
struct Hardware {
    Window windows[12];
    unsigned count = 0;
    A14_RARE bool add(uint32_t address, uint32_t bytes) {
        return count < sizeof windows / sizeof *windows && windows[count].open(address, bytes) && ++count;
    }
    A14_RARE const Window *find(uint32_t address) const {
        for (unsigned i = 0; i < count; ++i) if (address - windows[i].start < windows[i].bytes) return windows + i;
        return nullptr;
    }
    uint32_t read(uint32_t address) const { const Window *w = find(address); return w ? w->read(address - w->start) : 0; }
    void write(uint32_t address, uint32_t value) const { if (const Window *w = find(address)) w->write(address - w->start, value); }
    void sleep(unsigned ms) const { IOSleep(ms); }
    void delay(unsigned us) const { IODelay(us); }
};

// The 5 Gbit/s part of the second USB-C port (A14UsbFast.h). Off until "sysctl kern.a14_usb3=1", which counts from the next start on and is kept in
// a byte of the header of a14-adsp.bin: 1 on, 2 a start with it that has not run for a minute yet. The start after such a one has it off again.
constexpr uint32_t kFastAt = 40, kFastFresh = 0x100;
struct Fast {
    struct Engine {
        Window window;
        uint32_t read(uint32_t reg) const { return window.read(reg); }
        void write(uint32_t reg, uint32_t value) const { window.write(reg, value); }
        void delay(unsigned us) const { IODelay(us); }
        void sleep(unsigned ms) const { IOSleep(ms); }
    };
    using Bus = a14::GeniI2c<Engine>;
    using Part = a14::UsbFast<Hardware, Bus>;
    Hardware hardware;
    Engine engine;
    Bus bus{engine};
    Part part{hardware, bus};
    bool runs = false;

    // The supplies, the pins and the bus to the chip.
    A14_RARE bool open() {
        A14Rpmh<Window> rails("A14 ports");
        if (!rails.open()) return false;
        // The PHY's and the reference clock's supplies, the latter as x1e80100_tcsr_tx0_rpt4_rx4_regulators. HDMI has the first two as well.
        rails.rail("ldod2", 912);
        rails.rail("ldoj2", 1256);
        rails.rail("ldod1", 880);
        rails.rail("ldoj3", 880);
        rails.buffer("clka4");
        bool good = hardware.add(a14::kGcc, 0xb0000) && hardware.add(a14::kTcsr + 0x15000, 0x1000) && hardware.add(Part::kPhy, 0x3000);
        constexpr uint32_t pins[] = {Part::kData, Part::kClock, Part::kUpsideDown, Part::kReset, Part::k3300, Part::k1150, Part::k1800};
        for (const uint32_t pin : pins)
            good = good && hardware.add(a14::kTlmm + 0x1000 * pin, 0x1000);
        IOLog("A14 ports: USB-C 2 pins");
        for (unsigned i = 3; i < hardware.count; ++i) IOLog(" %x/%x", hardware.windows[i].read(0), hardware.windows[i].read(4));
        IOLog("\n");
        return good && part.bus() && engine.window.open(0x00b9c000, 0x4000) && bus.init();
    }
    A14_RARE bool start() {
        const bool on = open();
        const a14::FastStep step = on ? part.start() : a14::kFastNoBus;
        runs = step == a14::kFastReady;
        IOLog("A14 ports: USB 3 on USB-C 2: step=%d engine=%x/%x chip=%x upside down=%u failures=%u/%u\n", step, bus.firmware, bus.disabled, part.state,
              unsigned(part.turned), bus.failures, bus.timeouts);
        if (on && !runs) part.hide();
        return runs;
    }
    A14_RARE void turn(const a14::UsbCore &core, const Hardware &all) {
        const a14::FastStep step = part.turn();
        runs = step == a14::kFastReady;
        if (part.turns <= 20 || !runs) IOLog("A14 ports: USB 3 turned, upside down=%u step=%d chip=%x\n", unsigned(part.turned), step, part.state);
        if (runs) return;
        part.hide();
        a14::UsbPower<const Hardware>(all, core).slow();
    }
};
Fast *fast;
Fast *screenPart;                       // the same chip for a screen, of A14Hdmi.cpp's thread
volatile uint32_t fastAsked;            // by the sysctl, with kFastFresh, until it is on the drive
uint32_t fastNow;                       // what the next start does

int chooseFast(struct sysctl_oid *oid, void *, int, struct sysctl_req *request)
{
    int value = int(fastNow);
    const int error = sysctl_handle_int(oid, &value, 0, request);
    if (error || !request->newptr) return error;
    if (value < 0 || value > 1) return EINVAL;
    fastNow = uint32_t(value);
    __atomic_store_n(&fastAsked, uint32_t(value) | kFastFresh, __ATOMIC_RELEASE);
    return 0;
}
struct sysctl_oid fastChoice = SYSCTL_STRUCT_INIT(_kern, OID_AUTO, a14_usb3, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, nullptr, 0,
                                                  chooseFast, "I", "");

struct Host {
    A14Xhci *driver;
    const char *name;
    uint32_t now, told, same, reports, asleep;
    uint32_t streams, streamLines, streamRound;     // the events of isochronous transfers as last written to the log
    uint32_t ports[8], changes;         // PORTSC as last written to the log
    a14::Stuck stuck;
    const a14::UsbCore *core;
    Hardware *hardware;
};
Host hosts[2];
bool managed;           // IOKit's power management runs, and switches things on and off by itself

A14_RARE bool registerClasses()
{
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    void *handle = loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (handle) a14_ports_static_init();
    const OSReturn registered = handle ? OSMetaClass::postModLoad(handle) : kOSReturnError;
    if (registered) IOLog("A14 ports: USB load=%x classes=%x\n", unsigned(loaded), unsigned(registered));
    return !registered;
}

// Which drivers take USB keyboards and mice. The kernel part of macOS 27.3 has both, but asks for them only for a keyboard before login: later
// DriverKit's serve them, which does not run here. The first two are what Apple's IOUSBHostHIDDeviceSafeBoot asks for: a class alone matches nothing.
A14_RARE void matchInput()
{
    struct Pair { const char *key, *text; uint32_t number; };
    static const Pair wanted[3][6] = {
        {{"CFBundleIdentifier", "com.apple.driver.usb.IOUSBHostHIDDevice", 0}, {"IOClass", "IOUSBHostHIDDevice", 0}, {"HIDDefaultBehavior", "", 0},
         {"IOProviderClass", "IOUSBHostInterface", 0}, {"bInterfaceClass", nullptr, 3}, {"bInterfaceSubClass", nullptr, 0}},
        {{"CFBundleIdentifier", "com.apple.driver.usb.IOUSBHostHIDDevice", 0}, {"IOClass", "IOUSBHostHIDDevice", 0}, {"HIDDefaultBehavior", "", 0},
         {"IOProviderClass", "IOUSBHostInterface", 0}, {"bInterfaceClass", nullptr, 3}, {"bInterfaceSubClass", nullptr, 1}},
        {{"CFBundleIdentifier", "com.apple.iokit.IOHIDFamily", 0}, {"IOClass", "IOHIDEventDriver", 0}, {"IOProviderClass", "IOHIDInterface", 0},
         {"Transport", "USB", 0}, {"IOProbeScore", nullptr, 9000}},
    };
    OSArray *drivers = OSArray::withCapacity(3);
    for (const auto &pairs : wanted) {
        OSDictionary *settings = OSDictionary::withCapacity(6);
        for (const Pair &pair : pairs) {
            if (!pair.key) continue;
            OSObject *value = pair.text ? const_cast<OSSymbol *>(OSSymbol::withCString(pair.text)) : static_cast<OSObject *>(OSNumber::withNumber(pair.number, 32));
            if (settings && value) settings->setObject(pair.key, value);
            OSSafeReleaseNULL(value);
        }
        if (drivers && settings) drivers->setObject(settings);
        OSSafeReleaseNULL(settings);
    }
    // The one it has waits for macOS's driver loader when it is asked for a keyboard, and wins against these.
    OSDictionary *old = OSDictionary::withCapacity(1);
    OSString *name = OSString::withCString("IOUSBHostHIDDevice");
    if (old && name && old->setObject("IOClass", name)) gIOCatalogue->removeDrivers(old, false);
    OSSafeReleaseNULL(name);
    OSSafeReleaseNULL(old);
    if (!drivers || !gIOCatalogue->addDrivers(drivers, false)) IOLog("A14 ports: no input drivers\n");
    OSSafeReleaseNULL(drivers);
}

A14_RARE bool publish(Host &host, uint64_t address, uint32_t line, uint32_t number, bool lowFirst)
{
    static IOPMPowerState states[2] = {{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}};
    auto *nub = OSTypeAlloc(A14UsbNub);
    IODeviceMemory *range = IODeviceMemory::withRange(address, 0x8000);
    const OSObject *entry = range;
    OSArray *ranges = range ? OSArray::withObjects(&entry, 1) : nullptr;
    IOService *platform = IOService::getPlatform();
    auto *driver = OSTypeAlloc(A14Xhci);
    bool started = false;
    if (nub && nub->init() && ranges && driver && driver->init() && nub->attach(platform)) {
        nub->line = line;
        nub->setDeviceMemory(ranges);
        nub->setName("a14-usb");
        nub->setProperty("bus-number", &number, sizeof number);
        nub->PMinit();
        platform->joinPMtree(nub);
        if (!nub->registerPowerDriver(nub, states, 2)) {
            nub->makeUsable();
            nub->changePowerStateTo(1);
        }
        nub->registerService();
        IOMemoryMap *map = nub->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);     // stays, like the controller
        driver->registers = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        driver->lowFirst = lowFirst;
        driver->setProperty("kUSBSleepSupported", kOSBooleanTrue);
        started = map && driver->attach(nub) && driver->start(nub);
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    if (started) {
        host.driver = driver;
        driver->makeUsable();
        driver->changePowerStateTo(3);
        for (unsigned i = 0; i < 200 && !managed; ++i) {
            IOSleep(10);
            managed = driver->getPowerState() == 3;
        }
        IOLog("A14 ports: %s starts, power management=%u\n", host.name, unsigned(managed));
    }
    return started;
}

// The power management of IOKit does not run in this kernel, so whatever appears below a controller waits for power for good.
// This gives it. When it does run, all of it is at full power already.
A14_RARE void power(IOService *service, unsigned long state, IOService *from)
{
    static const char asked[] = "a14-power-asked", forced[] = "a14-power-forced";
    if (service->getPowerState() >= state) return;
    if (!service->getProperty(asked)) {
        service->setProperty(asked, kOSBooleanTrue);
        service->makeUsable();
        service->changePowerStateTo(state);
        service->changePowerStateToPriv(state);
        return;
    }
    // Still off in the next round: macOS's power management is not running, so do what it would do. Once, because nothing turns it off again.
    if (managed || service->getProperty(forced)) return;
    service->setProperty(forced, kOSBooleanTrue);
    if (!from) service->powerStateWillChangeTo(kIOPMPowerOn, state, service);
    else service->powerStateDidChangeTo(kIOPMPowerOn, 3, from);
    service->setPowerState(state, service);
    if (!from) service->powerStateDidChangeTo(kIOPMPowerOn, state, service);
}

struct Seen { uint32_t devices, sum, others, asleep; };

// The class a service hangs below in the power tree: its port for a USB device (a14-usb-power-tree.patch), not the root domain.
A14_RARE const char *powerParent(IOService *service)
{
    IORegistryEntry *link = service->getParentEntry(gIOPowerPlane);
    IORegistryEntry *parent = link ? link->getParentEntry(gIOPowerPlane) : nullptr;
    return parent ? parent->getMetaClass()->getClassName() : "nothing";
}

A14_RARE void visit(IOService *parent, unsigned depth, Seen &seen, bool tell)
{
    OSIterator *children = depth < 16 ? parent->getChildIterator(gIOServicePlane) : nullptr;
    while (OSObject *object = children ? children->getNextObject() : nullptr) {
        IOService *service = OSDynamicCast(IOService, object);
        if (!service || service->isInactive() || service->metaCast("IOUserClient")) continue;
        const bool port = service->metaCast("AppleUSBHostPort") != nullptr, device = service->metaCast("IOUSBHostDevice") != nullptr;
        const auto number = [&](const char *key) {
            OSNumber *value = OSDynamicCast(OSNumber, service->getProperty(key));
            return value ? value->unsigned32BitValue() : 0;
        };
        // Bit 4 of their log settings: a line for each change of power state ("kPowerStateOn -> kPowerStateSuspended"), and why.
        if (port || device) *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(service) + (port ? 0xb0 : 0x140)) |= 1u << 4;
        if (device) {
            ++seen.devices;
            seen.sum += uint32_t(service->getRegistryEntryID()) * 31 + 1;
            // A port (on is 3) must not be suspended while its device is on (2): a real controller transfers nothing then, and does not even
            // answer the command that stops the transfer. The power tree prevents it. Should it happen all the same, ask for the port here.
            if (service->getPowerState() == 2 && parent->metaCast("AppleUSBHostPort") && parent->getPowerState() < 3) {
                ++seen.asleep;
                parent->changePowerStateTo(3);
            }
        } else ++seen.others;
        if (tell && device) IOLog("A14 ports: %*s%s %x:%x speed=%u power=%u of port's %u below %s\n", int(depth), "", service->getMetaClass()->getClassName(),
                        number("idVendor"), number("idProduct"), number("Device Speed"), unsigned(service->getPowerState()),
                        unsigned(parent->getPowerState()), powerParent(service));
        else if (tell && !port) IOLog("A14 ports: %*s%s %x:%x speed=%u\n", int(depth), "", service->getMetaClass()->getClassName(), number("idVendor"),
                        number("idProduct"), number("Device Speed"));
        // With power management the ports only have to be asked, and what hangs on them follows.
        if ((port || !managed) && service->getProperty("IOPowerManagement")) {
            if (port) power(service, 3, nullptr);
            else if (device) power(service, 2, parent);
            else if (const unsigned long state = service->maxCapabilityForDomainState(kIOPMPowerOn)) power(service, state, nullptr);
        }
        visit(service, depth + 1, seen, tell);
    }
    OSSafeReleaseNULL(children);
}

// What a port that does not work is about: the controller's settings for its USB 2 part, that part's own, and its repeater.
A14_RARE void details(const Host &host)
{
    if (!host.core) return;
    static const uint8_t registers[] = {0x3c, 0x50, 0x54, 0x58, 0x5c, 0x60, 0x64, 0x68, 0x6c, 0x78, 0x7c, 0x94};
    const a14::UsbPower<Hardware> usb(*host.hardware, *host.core);
    IOLog("A14 ports: %s control=%x general=%x user=%x %x state=%x", host.name, usb.dwc(0xc110), usb.dwc(0xf8808), usb.dwc(0xc12c), usb.dwc(0xc11c), usb.dwc(0xc118));
    for (unsigned i = 0; i < host.core->phys; ++i) {
        const a14::UsbPhy &phy = host.core->phy[i];
        IOLog(", part %u: config=%x %x clock=%x phy", i, usb.dwc(0xc200 + 4 * i), usb.dwc(0xc2c0 + 4 * i), host.hardware->read(a14::kTcsr + phy.highClock));
        for (const uint8_t reg : registers) IOLog(" %x", host.hardware->read(phy.high + reg));
        if (phy.releasePin) IOLog(" pin=%x %x", host.hardware->read(a14::kTlmm + 0x1000 * phy.releasePin), host.hardware->read(a14::kTlmm + 0x1000 * phy.releasePin + 4));
    }
    IOLog("\n");
}

// Every change of a port, up to 200 lines, and a new start of the controller and its PHYs for a device that is there but never gets an address.
A14_RARE void care(Host &host, bool test)
{
    const volatile uint32_t *op = host.driver->registers + (host.driver->registers[0] & 0xff) / 4;
    const uint32_t ports = host.driver->registers[1] >> 24;
    bool connected = false, news = false;
    for (uint32_t i = 0; i < ports && i < 8; ++i) {
        const uint32_t now = op[0x100 + 4 * i];
        connected = connected || (now & 1);
        if (now == host.ports[i]) continue;
        host.ports[i] = now;
        if (host.changes++ < 200) IOLog("A14 ports: %s port %u is %x, status=%x\n", host.name, i + 1, now, op[1]);
        news = true;
    }
    host.driver->explain();
    const bool again = host.stuck.look(connected, host.driver->used) || test;
    if ((news && connected && !host.driver->used && host.changes < 40) || again) details(host);
    if (!again) return;
    const bool slowClock = host.stuck.starts == 2;
    IOLog("A14 ports: %s starts again, PHY clock=%s MHz\n", host.name, slowClock ? "19.2" : "38.4");
    if (host.core) a14::UsbPower<Hardware>(*host.hardware, *host.core).again(slowClock);
    __atomic_store_n(&host.driver->restart, true, __ATOMIC_RELEASE);
}

A14_RARE void look(Host &host, bool force)
{
    Seen seen = {};
    power(host.driver, 3, nullptr);
    visit(host.driver, 0, seen, false);
    host.driver->used = seen.devices != 0;
    if (host.driver->used && &host == &hosts[1]) __atomic_store_n(&a14_ports_dock, 1, __ATOMIC_RELAXED);
    if (seen.asleep && host.asleep < 20) {
        const volatile uint32_t *op = host.driver->registers + (host.driver->registers[0] & 0xff) / 4;
        IOLog("A14 ports: %s has %u suspended port(s) below a device that is on, asked for them (%u):", host.name, seen.asleep, ++host.asleep);
        for (uint32_t i = 0; i < host.driver->registers[1] >> 24 && i < 8; ++i) IOLog(" %x", op[0x100 + 4 * i]);
        IOLog("\n");
    }
    // Cameras and sound: a line as they begin and then every ten seconds. When the numbers stop while a camera is on, nothing arrives any more.
    if (++host.streamRound >= 50 && host.streams != host.driver->streamEvents && host.streamLines < 60) {
        host.streams = host.driver->streamEvents;
        host.streamRound = 0;
        ++host.streamLines;
        IOLog("A14 ports: %s stream events=%u, at most %u in one look\n", host.name, host.streams, host.driver->streamMost);
    }
    // Said once it has been the same for two seconds, and not forever if a device keeps coming and going.
    const uint32_t now = seen.sum + seen.others;
    host.same = now == host.now ? host.same + 1 : 0;
    host.now = now;
    if (!force && (host.same != 10 || now == host.told || host.reports >= 30)) return;
    host.told = now;
    ++host.reports;
    const volatile uint32_t *op = host.driver->registers + (host.driver->registers[0] & 0xff) / 4;
    const uint32_t ports = host.driver->registers[1] >> 24;
    IOLog("A14 ports: %s devices=%u limits=%x cmd=%x status=%x power=%u", host.name, seen.devices, host.driver->registers[1], op[0], op[1],
          unsigned(host.driver->getPowerState()));
    for (uint32_t i = 0; i < ports && i < 8; ++i) IOLog(" %x", op[0x100 + 4 * i]);
    IOLog("\n");
    if (seen.devices) visit(host.driver, 1, seen, true);
}

A14_RARE bool prepare(const a14::UsbCore &core, Hardware &hardware, Window &smmu, IOBufferMemoryDescriptor *table, uint32_t &bank)
{
    a14::UsbPower<Hardware> usb(hardware, core);
    const uint32_t gcc = a14::kGcc;
    IOLog("A14 ports: %s before: power=%x reset=%x clocks=%x %x %x", core.name, hardware.read(gcc + core.power), hardware.read(gcc + core.reset),
          hardware.read(gcc + core.clocks[0]), hardware.read(gcc + core.clocks[1]), hardware.read(gcc + core.clocks[4]));
    if (usb.answers()) IOLog(" id=%x control=%x general=%x", usb.dwc(0xc120), usb.dwc(0xc110), usb.dwc(0xf8808));
    // How the firmware left the PHYs, which is what works in its own menus.
    for (unsigned i = 0; i < core.phys; ++i) {
        const a14::UsbPhy &phy = core.phy[i];
        if ((hardware.read(gcc + phy.highReset) & 1) || !(hardware.read(a14::kTcsr + phy.highClock) & 1)) continue;
        IOLog(", part %u: clock=%x %x %x", i, hardware.read(phy.high + 0x54), hardware.read(phy.high + 0x5c), hardware.read(phy.high + 0x60));
    }
    IOLog("\n");
    a14::UsbStep links[2] = {};
    const a14::UsbStep step = usb.start(links, [&core] { return fast && &core == &a14::kUsbCores[1] && fast->start(); });
    IOLog("A14 ports: %s start=%d fast=%d %d", core.name, step, links[0], links[1]);
    if (step == a14::kUsbReady || step >= a14::kUsbNoCore)
        IOLog(" id=%x version=%x cap=%x params=%x control=%x general=%x", usb.dwc(0xc120), usb.dwc(0xc1a0), usb.dwc(0), usb.dwc(4), usb.dwc(0xc110), usb.dwc(0xf8808));
    IOLog("\n");
    if (step != a14::kUsbReady) return false;
    a14::SmmuPlace place;
    const int answer = a14::smmuCached(smmu, core.stream, 0x1420, table->getPhysicalSegment(0, nullptr, 0), bank, place);
    IOLog("A14 ports: %s memory=%d bank=%u group=%u was %x %x\n", core.name, answer, place.bank, place.group, place.match, place.target);
    return answer == a14::kCachedDone;
}

// Two supplies are the drive's as well, and on. These are the ports' own.
A14_RARE void supplies()
{
    A14Rpmh<Window> rails("A14 ports");
    if (!rails.open()) return;
    rails.rail("ldoe2", 880);
    rails.rail("ldoe3", 1200);
    rails.rail("ldoc3", 912);
    rails.rail("ldob4", 1800);
    rails.rail("ldob13", 3072);
    rails.rail("ldod3", 1800);
    rails.rail("ldob14", 3072);
    // The reference clock on its way to the PHYs (x1e80100_tcsr_tx1_rpt0_rx0_regulators and tx0_rpt3_rx3 in tcsrcc-x1e80100.c).
    rails.rail("ldoi3", 880);
    rails.rail("ldoj3", 880);
    rails.rail("ldoj2", 1256);
}

A14_RARE void startPorts()
{
    auto *hardware = IONew(Hardware, 1);
    auto *smmu = IONew(Window, 1);
    auto *table = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), 4096, 4096);
    if (!hardware || !smmu || !table || table->prepare()) return;
    new (hardware) Hardware;
    new (smmu) Window;
    auto *entries = static_cast<uint64_t *>(table->getBytesNoCopy());
    a14::smmuCachedTable(entries);
    CleanPoC_DcacheRegion(vm_offset_t(entries), 4096);
    supplies();
    bool mapped = smmu->open(0x15000000, 0x100000) && hardware->add(a14::kGcc, 0xb0000) && hardware->add(a14::kTcsr + 0x15000, 0x1000) &&
                  hardware->add(a14::kTlmm + 0x1000 * 184, 0x1000) && hardware->add(0x088e0000, 0x8000) && hardware->add(0x00fd9000, 0x1000) &&
                  hardware->add(0x0c400000, 0x4000) && hardware->add(0x0c432000, 0x4000) && hardware->add(0x0c440000, 0x8000) && hardware->add(0x0c500000, 0x400000);
    uint32_t bank = 0xff;
    for (unsigned i = 0; mapped && i < 2; ++i) {
        const a14::UsbCore &core = a14::kUsbCores[i];
        if (!hardware->add(core.base, 0xfd000)) break;
        if (i) IOLog("A14 ports: repeater=%x\n", unsigned(a14::usbRepeater(*hardware)));
        hosts[i].name = core.name;
        hosts[i].core = &core;
        hosts[i].hardware = hardware;
        if (prepare(core, *hardware, *smmu, table, bank)) IOLog("A14 ports: %s driver=%u\n", core.name, unsigned(publish(hosts[i], core.base, core.interrupt, i + 1, false)));
    }
    // The table and the windows stay: the controllers use the one, and a fault report the others.
}

// The emulator's second USB controller, which sits on its PCI bus, instead of the laptop's two.
A14_RARE void startEmulator()
{
    Window config;
    if (!config.open(0x3f000000, 0x100000)) return;
    for (uint32_t slot = 0, found = 0; slot < 32; ++slot) {
        const uint32_t at = slot << 15;
        if (config.read(at + 8) >> 8 != 0x0c0330 || ++found < 2) continue;
        config.write(at + 4, 6);
        const uint64_t base = (config.read(at + 0x10) & ~15u) | uint64_t(config.read(at + 0x14)) << 32;
        const uint32_t pin = (config.read(at + 0x3c) >> 8 & 0xff) - 1;
        hosts[0].name = "emulator";
        const bool started = publish(hosts[0], base, 32 + 3 + ((slot + pin) & 3), 1, true);
        IOLog("A14 ports: emulator slot=%u base=%llx driver=%u\n", slot, base, unsigned(started));
        return;
    }
}

constexpr uint32_t kMarkAt = 24;    // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 1;             // the next one after a change that makes new tries worthwhile

void work(void *mode, wait_result_t)
{
    const bool emulator = reinterpret_cast<uintptr_t>(mode) == 2;
    bool go = emulator;
    if (!emulator) {
        // After the desktop's own start. A start that never came back from here leaves its mark, and after two of those the ports stay off.
        int mark = -1;
        for (unsigned i = 0; i < 60 && mark < 0; ++i) {
            IOSleep(1000);
            mark = a14_drive_mark(kMarkAt, -1);
        }
        IOSleep(15000);
        const int tries = mark >> 2 == kTry ? mark & 3 : 0;
        go = mark >= 0 && tries < 2 && a14_drive_mark(kMarkAt, kTry << 2 | (tries + 1)) >= 0;
        IOLog("A14 ports: mark=%d go=%u\n", mark, unsigned(go));
    }
    if (go && registerClasses()) {
        matchInput();
        if (!emulator) {
            const int kept = a14_drive_mark(kFastAt, -1);
            if (kept == 1 && a14_drive_mark(kFastAt, 2) == 2) fast = IONew(Fast, 1);
            if (fast) new (fast) Fast;
            else if (kept > 0) (void)a14_drive_mark(kFastAt, 0);
            fastNow = fast != nullptr;
            IOLog("A14 ports: USB 3 on USB-C 2 wanted=%u (%d)\n", fastNow, kept);
        }
        sysctl_register_oid(&fastChoice);
        if (emulator) startEmulator();
        else startPorts();
        for (unsigned round = 0;; ++round) {
            for (Host &host : hosts) {
                if (!host.driver) continue;
                look(host, round == 50);
                care(host, emulator && round == 120);     // well before the sleep test, which a new start would disturb
            }
            // Alive for ten seconds with the ports on.
            if (round == 50 && !emulator) (void)a14_drive_mark(kMarkAt, 0);
            if (fast && fast->runs && hosts[1].driver && fast->part.moved()) fast->turn(*hosts[1].core, *hosts[1].hardware);
            if (round == 300 && fast && fastNow) (void)a14_drive_mark(kFastAt, 1);
            if (const uint32_t asked = __atomic_exchange_n(&fastAsked, 0u, __ATOMIC_ACQUIRE); asked && !emulator)
                IOLog("A14 ports: USB 3 from the next start on=%u kept=%d\n", asked & 1, a14_drive_mark(kFastAt, int(asked & 1)));
            IOSleep(200);
        }
    }
    thread_terminate(current_thread());
}

}  // namespace

// For A14Hdmi.cpp: the second USB-C port's lines go to a screen (A14PortTalk.h, `screen`), or with 0 back. Not together with kern.a14_usb3, which has
// the PHY for itself.
extern "C" A14_RARE bool a14_ports_screen(uint32_t how, bool again)
{
    static bool ready;
    if (!how) {
        if (ready) screenPart->part.rest();
        return true;
    }
    if (fast) {
        IOLog("A14 ports: no screen on USB-C 2, USB 3 is on there (kern.a14_usb3)\n");
        return false;
    }
    if (!screenPart) {
        screenPart = IONew(Fast, 1);
        if (!screenPart) return false;
        new (screenPart) Fast;
        ready = screenPart->open();
    }
    Fast &f = *screenPart;
    const bool turned = how & 0x80;
    const a14::FastStep step = ready ? f.part.screen(turned, how & 0x3f, again) : a14::kFastNoBus;
    IOLog("A14 ports: a screen on USB-C 2: step=%d pins=%u upside down=%u/%u engine=%x/%x chip=%x failures=%u/%u\n", step, how & 0x3f, unsigned(turned),
          unsigned(ready && f.part.upsideDown()), f.bus.firmware, f.bus.disabled, f.part.state, f.bus.failures, f.bus.timeouts);
    uint8_t bytes[16] = {};
    if (ready && f.part.look(bytes, sizeof bytes)) {
        char text[3 * sizeof bytes + 1] = {};
        for (unsigned i = 0; i < sizeof bytes; ++i) snprintf(text + 3 * i, 4, " %02x", bytes[i]);
        IOLog("A14 ports: the chip at USB-C 2, reset=%u:%s\n", unsigned(again), text);
    }
    return step == a14::kFastReady;
}

// For A14Sleep.cpp, on the last core with interrupts off: whether a suspended device asks for the wake. Its port then stays in "resume" (15) until
// macOS's driver finishes that. A device behind a hub asks through the hub.
extern "C" bool a14_ports_waking(void)
{
    for (const Host &host : hosts) {
        if (!host.driver) continue;
        const volatile uint32_t *op = host.driver->registers + (host.driver->registers[0] & 0xff) / 4;
        for (uint32_t i = 0; i < host.driver->registers[1] >> 24; ++i)
            if (a14::portResumes(op[0x100 + 4 * i])) return true;
    }
    return false;
}

extern "C" void a14_ports_probe(void)
{
    unsigned mode = 1;
    PE_parse_boot_argn("a14-ports", &mode, sizeof mode);
    thread_t thread = nullptr;
    if (mode && kernel_thread_start(work, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
