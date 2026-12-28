// SPDX-License-Identifier: BSD-2-Clause-Patent
// The A14's keyboard and touchpad: two HID over I2C devices on GENI serial engines (Linux x1-asus-zenbook-a14.dtsi), published as
// IOHIDDevices. Polled: one thread per device reads a report whenever the device holds its interrupt line low.
// The touchpad reports fingers. macOS sees them as the frames of a MacBook's trackpad, through Apple's own trackpad driver, which
// makes the pointer, scrolling and gestures. That driver passes on no button from such frames (it takes a pointer event from reports
// with ID 2 only, once HSTouchHIDService is set), so a plain mouse device beside it carries the button, and the motion while it is
// down. Until macOS asks for frames, when it ignores them, or after Ctrl+Alt+T on the keyboard, the mouse carries everything.
// The device class is adapted from UniXNU-sheng KeyboardCover.cpp and HidInputProbe.cpp.
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>

// IOHIDFamily's event, up to the last method that the test calls. Its own header needs one that Apple does not publish, so it is kept
// out. Only the order of the methods and the types of the called ones matter.
#define _IOKIT_IOHIDEVENT_H
class IOHIDEvent : public OSObject {
public:
    virtual void appendChild(IOHIDEvent *child);
    virtual AbsoluteTime getTimeStamp();
    virtual void setTimeStamp(AbsoluteTime time);
    virtual uint32_t getType();
    virtual void setType(uint32_t type);
    virtual uint16_t getPhase();
    virtual void setPhase(uint16_t phase);
    virtual IOHIDEvent *getEvent(uint32_t type, IOOptionBits options);
    virtual SInt32 getIntegerValue(uint32_t key, IOOptionBits options);
};

#include <IOKit/hidevent/IOHIDEventService.h>

#include "A14PowerButton.h"
#include "A14TopRow.h"
#include "A14KeyLight.h"
#include "A14HidI2c.h"
#include "A14Touchpad.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void a14_input_static_init(void) __asm__("__GLOBAL__sub_I_A14Input.cpp");
extern "C" bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
extern "C" bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);
extern "C" volatile uint32_t native_legacy_swapstat[16];   // 11: pictures shown
extern "C" uint32_t yoga_gui_starts[2];   // starts of hidd and of WindowServer, counted at each exec
extern "C" void a14_heat_bus(volatile uint32_t *engine);   // A14Heat.cpp
extern "C" void a14_keyboard_tap(void);
extern "C" { uint32_t a14_pad_presses; }  // of the touchpad's button

static a14::KeyLight keyLight;
static uint32_t keyLightServed;   // the keyboard's thread looks after it

// For A14Sleep.cpp, from a thread. Going to sleep waits until the light is off, for at most a fifth of a second.
extern "C" void a14_keyboard_light_asleep(bool asleep)
{
    if (!__atomic_load_n(&keyLightServed, __ATOMIC_ACQUIRE)) return;
    keyLight.sleep(asleep);
    for (unsigned i = 0; asleep && i < 50 && !keyLight.dark(); ++i) IOSleep(4);
}

class A14InputDevice : public IOHIDDevice {
    OSDeclareDefaultStructors(A14InputDevice)
    IOWorkLoop *inputLoop = nullptr;
    IOCommandGate *gate = nullptr;
    IOBufferMemoryDescriptor *report = nullptr;
    const uint8_t *map = nullptr;
    const char *product = nullptr;
    uint32_t mapLength = 0;
    uint16_t vendorId = 0, productId = 0;
    bool gateAdded = false, reporting = false, lightKeys = false;
    a14::KeyLight *light = nullptr;
    // A trackpad has a size, in 0.01 mm.
    uint32_t padWidth = 0, padHeight = 0, wanted = 0, asked = 0;

    static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
        A14InputDevice *self = static_cast<A14InputDevice *>(owner);
        const uintptr_t count = reinterpret_cast<uintptr_t>(length);
        if (self->reporting) return kIOReturnNotReady;
        // handleReport consumes the bytes before it returns.
        self->reporting = true;
        self->report->setLength(count);
        const IOReturn result = self->report->writeBytes(0, bytes, count) == count
            ? self->handleReport(self->report, kIOHIDReportTypeInput, 0) : kIOReturnNoSpace;
        self->reporting = false;
        return result;
    }

public:
    // descriptor and name stay owned by the caller, for good.
    void configure(const uint8_t *descriptor, uint32_t length, const char *name, uint16_t vendor, uint16_t id) {
        map = descriptor; mapLength = length; product = name; vendorId = vendor; productId = id;
    }
    void makeTrackpad(uint32_t width, uint32_t height) { padWidth = width; padHeight = height; }
    void makeLight(a14::KeyLight &l) { light = &l; }
    void makeLightKeys() { lightKeys = true; }
    // Whether macOS has asked this trackpad for its frames.
    bool framesWanted() const { return __atomic_load_n(&wanted, __ATOMIC_RELAXED); }
    IOReturn getReport(IOMemoryDescriptor *out, IOHIDReportType type, IOOptionBits options) override {
        if (light && out && type == kIOHIDReportTypeFeature) {
            uint8_t bytes[a14::KeyLight::kLevelReport];
            const uint32_t length = light->get(uint8_t(options), bytes);
            return length && out->getLength() >= length && out->writeBytes(0, bytes, length) == length ? kIOReturnSuccess : kIOReturnUnsupported;
        }
        if (!padWidth || !out) return IOHIDDevice::getReport(out, type, options);
        uint8_t bytes[24];
        const uint32_t length = type == kIOHIDReportTypeFeature
            ? a14::TrackpadFrames::feature(uint8_t(options), padWidth, padHeight, framesWanted(), bytes) : 0;
        const bool done = length && out->getLength() >= length && out->writeBytes(0, bytes, length) == length;
        if (__atomic_fetch_add(&asked, 1u, __ATOMIC_RELAXED) < 40)
            IOLog("A14 input: trackpad get type=%u id=%02x room=%u -> %u\n", unsigned(type), unsigned(options & 0xff),
                  unsigned(out->getLength()), done ? length : 0);
        return done ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    IOReturn setReport(IOMemoryDescriptor *in, IOHIDReportType type, IOOptionBits options) override {
        if (light && in && type == kIOHIDReportTypeFeature) {
            uint8_t bytes[a14::KeyLight::kLevelReport] = {};
            // The kernel panics when more is read than there is, and the two reports differ in length.
            const uint32_t length = in->getLength() < sizeof bytes ? uint32_t(in->getLength()) : uint32_t(sizeof bytes);
            return in->readBytes(0, bytes, length) == length && light->set(bytes, length) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        if (!padWidth || !in) return IOHIDDevice::setReport(in, type, options);
        uint8_t bytes[4] = {};
        const uint32_t length = in->getLength() < sizeof bytes ? uint32_t(in->getLength()) : uint32_t(sizeof bytes);
        (void)in->readBytes(0, bytes, length);
        if (type == kIOHIDReportTypeFeature && (options & 0xff) == 2 && length >= 2)
            __atomic_store_n(&wanted, uint32_t(bytes[1] != 0), __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&asked, 1u, __ATOMIC_RELAXED) < 40)
            IOLog("A14 input: trackpad set type=%u id=%02x length=%u: %02x %02x %02x %02x\n", unsigned(type), unsigned(options & 0xff),
                  unsigned(in->getLength()), bytes[0], bytes[1], bytes[2], bytes[3]);
        return kIOReturnSuccess;
    }
    IOReturn submit(uint8_t *bytes, uint32_t length) {
        if (!gate || !length || length > a14::kMaxInput) return kIOReturnBadArgument;
        return gate->runAction(&A14InputDevice::submitAction, bytes, reinterpret_cast<void *>(uintptr_t(length)));
    }
    IOWorkLoop *getWorkLoop() const override { return inputLoop; }
    OSString *newTransportString() const override { return OSString::withCString("I2C"); }
    OSString *newProductString() const override { return OSString::withCString(product); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(vendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(productId, 32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out || !map) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(map, mapLength, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        gate = inputLoop ? IOCommandGate::commandGate(this) : nullptr;
        if (!gate || inputLoop->addEventSource(gate) != kIOReturnSuccess) return false;
        gateAdded = true;
        report = IOBufferMemoryDescriptor::withCapacity(a14::kMaxInput, kIODirectionNone);
        if (!report) return false;
        // The generic HID event driver, except for the trackpad, and no accessory approval prompt: both parts are inside the laptop.
        // The keyboard's light has no events.
        if (!padWidth && !light) setProperty("HIDDefaultBehavior", true);
        if (lightKeys) setProperty("AppleVendorSupported", true);   // or the event driver passes over Apple's own page
        setProperty("Built-In", true);
        return IOHIDDevice::start(provider);
    }
    void free() override {
        if (gateAdded) inputLoop->removeEventSource(gate);
        OSSafeReleaseNULL(report);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(A14InputDevice, IOHIDDevice)

namespace {

volatile uint32_t *mapPage(uint32_t base, uint32_t size = 0x1000)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    IOMemoryMap *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(memory);
    // Mapped for the life of the kernel.
    return mapping ? reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress()) : nullptr;
}

struct Mmio {
    volatile uint32_t *base = nullptr;
    unsigned faults = 0;
    uint32_t read(uint32_t reg) {
        uint32_t value = 0;
        uint64_t esr = 0;
        if (!yoga_safe_mmio_rd32(base + reg / 4, &value, &esr)) { ++faults; return 0; }
        return value;
    }
    void write(uint32_t reg, uint32_t value) {
        uint64_t esr = 0;
        if (!yoga_safe_mmio_wr32(base + reg / 4, value, &esr)) ++faults;
    }
    void delay(unsigned us) { IODelay(us); }
    void sleep(unsigned ms) { IOSleep(ms); }
};

constexpr uint32_t kGcc = 0x00100000, kTlmm = 0x0f100000, kClockOff = 1u << 31, kNoPin = ~0u;

struct Port {
    const char *name, *product, *bcm;
    uint32_t engine;                   // GENI serial engine
    uint8_t address;                   // I2C address; the HID descriptor is at register 1
    uint32_t interruptPin, pull, dataPin;   // TLMM pins; the clock is the pin after the data pin
    uint32_t vote, voteBits;           // GCC branch vote: both AHB clocks, core, core 2x, engine
    uint32_t wrapper[4], branch, rcg;  // GCC clock status, and the engine's clock source
    bool mouse;
};
const Port kPorts[2] = {
    {"keyboard", "Zenbook Keyboard", "QUP1", 0x00a80000, 0x15, 67, 3, 32, 0x52008, 0x1fu << 18,
     {0x23150, 0x23154, 0x23158, 0x23168}, 0x18004, 0x18010, false},
    {"touchpad", "Zenbook Touchpad", "QUP0", 0x00b80000, 0x15, 3, 0, 0, 0x52020, 0x1fu << 6,
     {0x23000, 0x23004, 0x23008, 0x23018}, 0x42004, 0x42010, true},
};
// The bus of the controller that runs the fan (Linux i2c5; I2C6 in the ACPI tables). No interrupt pin: A14Heat.cpp does the talking.
const Port kFanPort = {"fan", nullptr, "QUP0", 0x00b94000, 0x5b, kNoPin, 0, 20, 0x52020, 0xfu << 6 | 1u << 15,
                       {0x23000, 0x23004, 0x23008, 0x23018}, 0x4262c, 0x42638, false};

Mmio pageAt(uint32_t physical)
{
    Mmio page;
    page.base = mapPage(physical & ~0xfffu);
    return page;
}

// Keeps the QUP's core clock request on. Linux sends the same minimum vote, and the boot firmware's may be gone by now.
void voteCore(const char *name)
{
    Mmio db, rsc;
    db.base = mapPage(0x81c60000, 0x20000);
    rsc.base = mapPage(0x17520000, 0x2000);
    if (!db.base || !rsc.base) return;
    uint32_t wanted = 0, address = 0;
    memcpy(&wanted, name, 4);
    // cmd-db: 8 slave records of 16 bytes at 8, then from byte 144 entries of 24 bytes (name, priorities, address, aux).
    for (uint32_t s = 0; db.read(4) == 0x0c0330db && s < 8 && !address; ++s) {
        const uint32_t head = db.read(8 + 16 * s), count = db.read(12 + 16 * s) >> 16;
        if (!(head & 0xffff)) break;
        for (uint32_t i = 0; i < count && !address; ++i) {
            const uint32_t at = 144 + (head >> 16) + 24 * i;
            if (at + 24 > 0x20000) break;
            if (db.read(at) == wanted && !db.read(at + 4)) address = db.read(at + 16);
        }
    }
    const uint32_t id = rsc.read(0);
    if (address) {
        // One active-only write request in TCS 2, as Linux rpmh-rsc.c issues it (register layout of RSC version 3 or older).
        const bool v3 = (id >> 16 & 0xff) >= 3;
        const uint32_t tcs = 0xd00 + 672 * 2, control = tcs + (v3 ? 0x24 : 0x14);
        rsc.write(control, 0);
        rsc.write(0xd00 + 8, 1u << 2);
        rsc.write(tcs + (v3 ? 0x34 : 0x30), 0x10108);
        rsc.write(tcs + (v3 ? 0x38 : 0x34), address);
        rsc.write(tcs + (v3 ? 0x3c : 0x38), 0x60004001);   // commit, valid, average 1, peak 1
        rsc.write(tcs + (v3 ? 0x20 : 0x10), 1);
        rsc.write(tcs + (v3 ? 0x2c : 0x1c), 1);
        rsc.write(control, 1u << 16);
        rsc.write(control, 1u << 16 | 1u << 24);
        IOSleep(2);
        rsc.write(0xd00 + 8, 1u << 2);
        rsc.write(control, 0);
        rsc.write(tcs + (v3 ? 0x2c : 0x1c), 0);
    }
    IOLog("A14 input: %s vote address=%x rsc=%x faults=%u/%u\n", name, address, id, db.faults, rsc.faults);
}

bool clocksOn(const Port &port, Mmio &wrapper, Mmio &engine)
{
    for (unsigned tries = 0; tries < 200; ++tries) {
        bool on = !(engine.read(port.branch & 0xfff) & kClockOff);
        for (uint32_t reg : port.wrapper) {
            const uint32_t v = wrapper.read(reg & 0xfff);
            if ((v & kClockOff) && !(v & 2)) on = false;   // bit 1: gated by hardware while idle
        }
        if (on) return true;
        IODelay(50);
    }
    return false;
}

// The engine's registers can only be touched with its clocks running, so everything here is checked before the first access.
bool powerPort(const Port &port)
{
    Mmio vote = pageAt(kGcc + port.vote), wrapper = pageAt(kGcc + port.wrapper[0]), engine = pageAt(kGcc + port.branch);
    if (!vote.base || !wrapper.base || !engine.base) return false;
    const uint32_t before = vote.read(port.vote & 0xfff), rcg = port.rcg & 0xfff, source = engine.read(rcg + 4);
    vote.write(port.vote & 0xfff, before | port.voteBits);
    bool on = clocksOn(port, wrapper, engine);
    if (!on) {
        voteCore(port.bcm);
        on = clocksOn(port, wrapper, engine);
    }
    if (on && source) {
        // The 19.2 MHz crystal, undivided: what the bus timing in A14HidI2c.h is for.
        engine.write(rcg + 4, 0);
        engine.write(rcg, engine.read(rcg) | 1);
        for (unsigned i = 0; i < 500 && (engine.read(rcg) & 1); ++i) IODelay(1);
    }
    IOLog("A14 input: %s clocks on=%u vote=%08x wrap=%08x %08x %08x %08x engine=%08x source=%x->%x cmd=%x faults=%u\n",
          port.name, unsigned(on), before, wrapper.read(port.wrapper[0] & 0xfff), wrapper.read(port.wrapper[1] & 0xfff),
          wrapper.read(port.wrapper[2] & 0xfff), wrapper.read(port.wrapper[3] & 0xfff), engine.read(port.branch & 0xfff),
          source, engine.read(rcg + 4), engine.read(rcg), vote.faults + wrapper.faults + engine.faults);
    return on && !(vote.faults + wrapper.faults + engine.faults);
}

// TLMM pin control: bits 1:0 pull, 5:2 function (0 GPIO, 1 the engine's), 9 output enable, 13 the strong I2C pull-up.
void setupPins(const Port &port, Mmio &interruptPin)
{
    if (port.interruptPin != kNoPin) interruptPin = pageAt(kTlmm + 0x1000 * port.interruptPin);
    Mmio data = pageAt(kTlmm + 0x1000 * port.dataPin), clock = pageAt(kTlmm + 0x1000 * (port.dataPin + 1));
    if (!data.base || !clock.base) return;
    const uint32_t irq = interruptPin.base ? interruptPin.read(0) : 0, sda = data.read(0), scl = clock.read(0);
    if (interruptPin.base) interruptPin.write(0, (irq & ~0x23fu) | port.pull);
    if ((sda >> 2 & 0xf) != 1) data.write(0, (sda & ~0x23fu) | 1u << 13 | 1u << 2 | 3);
    if ((scl >> 2 & 0xf) != 1) clock.write(0, (scl & ~0x23fu) | 1u << 13 | 1u << 2 | 3);
    IOLog("A14 input: %s pins irq=%08x->%08x level=%u sda=%08x scl=%08x levels=%u%u\n", port.name, irq,
          interruptPin.base ? interruptPin.read(0) : 0, interruptPin.base ? interruptPin.read(4) & 1 : 9, sda, scl, data.read(4) & 1, clock.read(4) & 1);
}

void logBytes(const char *name, const char *what, const uint8_t *bytes, uint32_t length)
{
    char line[2 * 40 + 1];
    for (uint32_t at = 0; at < length; at += 40) {
        const uint32_t n = length - at < 40 ? length - at : 40;
        for (uint32_t i = 0; i < n; ++i) snprintf(line + 2 * i, 3, "%02x", bytes[at + i]);
        IOLog("A14 input: %s %s %u: %s\n", name, what, at, line);
    }
}

bool registerClass()
{
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        IOLog("A14 input: IOHIDFamily load=%x\n", unsigned(loaded));
        return false;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    a14_input_static_init();
    const OSReturn rc = OSMetaClass::postModLoad(handle);
    if (rc) IOLog("A14 input: class registration=%x\n", unsigned(rc));
    return !rc;
}

OSDictionary *addPersonality(OSDictionary *personality)
{
    const OSObject *entry = personality;
    OSArray *drivers = OSArray::withObjects(&entry, 1);
    if (!drivers || !gIOCatalogue->addDrivers(drivers, false)) IOLog("A14 input: a driver's settings were not added\n");
    OSSafeReleaseNULL(drivers);
    return personality;
}

struct Settings {
    OSDictionary *dictionary;
    void text(const char *key, const char *value) {
        const OSSymbol *symbol = OSSymbol::withCString(value);
        if (symbol) dictionary->setObject(key, symbol);
        OSSafeReleaseNULL(symbol);
    }
    void number(const char *key, uint32_t value) {
        OSNumber *object = OSNumber::withNumber(value, 32);
        if (object) dictionary->setObject(key, object);
        OSSafeReleaseNULL(object);
    }
    void flag(const char *key, bool value) { dictionary->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse); }
    Settings inner(const char *key) { return {OSDynamicCast(OSDictionary, dictionary->getObject(key))}; }
};

// macOS serves ordinary keyboards and mice from a DriverKit process. IOHIDFamily still has the kernel event driver that process
// replaced, so match it to this device: input then works without DriverKit, and its high score keeps the choice the same each boot.
// speed scales the motion in a report before the pointer's acceleration curve, which expects 67 reports a second.
void matchEventDriver(uint16_t vendor, uint16_t id, uint32_t speed = 0)
{
    Settings s = {OSDictionary::withCapacity(8)};
    if (!s.dictionary) return;
    s.text("CFBundleIdentifier", "com.apple.iokit.IOHIDFamily");
    s.text("IOClass", "IOHIDEventDriver");
    s.text("IOProviderClass", "IOHIDInterface");
    s.text("Transport", "I2C");
    s.number("VendorID", vendor);
    s.number("ProductID", id);
    s.number("IOProbeScore", 9000);
    if (speed) s.number("HIDPointerAccelerationMultiplier", speed);
    addPersonality(s.dictionary)->release();
}

// Apple's driver for trackpads that speak HID is in this kernel, with the settings for one external trackpad: the pointer and
// scrolling curves are the ones of every recent MacBook. Changes the rest to what macOS has for a MacBook whose trackpad has a real
// button instead of a force sensor and haptics. UnleashUnsupported stays out, so that macOS says when it wants frames.
bool matchTrackpadDriver(uint16_t vendor, uint16_t id)
{
    Settings key = {OSDictionary::withCapacity(1)};
    if (!key.dictionary) return false;
    key.text("IOClass", "AppleMultitouchTrackpadHIDEventDriver");
    SInt32 generation = 0;
    OSOrderedSet *found = gIOCatalogue->findDrivers(key.dictionary, &generation);
    key.dictionary->release();
    OSDictionary *apple = found ? OSDynamicCast(OSDictionary, found->getFirstObject()) : nullptr;
    OSCollection *copy = apple ? apple->copyCollection() : nullptr;
    Settings s = {OSDynamicCast(OSDictionary, copy)};
    Settings touch = s.dictionary ? s.inner("DefaultMultitouchProperties") : Settings{nullptr};
    Settings choices = s.dictionary ? s.inner("ApplePreferencesDefaultPreferences") : Settings{nullptr};
    const bool usable = touch.dictionary && choices.dictionary;
    if (usable) {
        s.dictionary->removeObject("IOCFPlugInTypes");
        s.dictionary->removeObject("ProductIDArray");
        s.dictionary->removeObject("IOPersonalityPublisher");
        s.text("Transport", "I2C");
        s.number("VendorID", vendor);
        s.number("ProductID", id);
        s.number("IOProbeScore", 9000);
        s.flag("BuildAMDAtStart", true);
        s.flag("BuildAMDWithMTInit", false);
        s.flag("SupportReportInfo", false);
        s.flag("TrackpadEmbedded", true);
        touch.dictionary->removeObject("IOCFPlugInTypes");
        touch.dictionary->removeObject("SupportsSilentClick");
        touch.flag("ActuationSupported", false);
        touch.flag("ForceSupported", false);
        touch.flag("GesturesBlockDeviceClicks", true);
        touch.flag("HSTouchHIDService", true);
        touch.flag("MT Built-In", true);
        choices.number("TrackpadThreeFingerTapGesture", 0);
        choices.number("TrackpadTwoFingerDoubleTapGesture", 1);
        choices.number("TrackpadTwoFingerFromRightEdgeSwipeGesture", 3);
        addPersonality(s.dictionary);
    }
    IOLog("A14 input: trackpad driver settings found=%u usable=%u\n", found ? found->getCount() : 0, unsigned(usable));
    OSSafeReleaseNULL(copy);
    OSSafeReleaseNULL(found);
    return usable;
}

// prepare(device) may make it a special one before it starts.
template<class Prepare>
A14InputDevice *publish(const uint8_t *descriptor, uint32_t length, const char *product, uint16_t vendor, uint16_t id, Prepare prepare)
{
    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *resource = match ? IOService::waitForMatchingService(match, 30000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    A14InputDevice *device = resource ? new A14InputDevice : nullptr;
    bool attached = false, started = false;
    if (device && device->init()) {
        device->configure(descriptor, length, product, vendor, id);
        prepare(*device);
        attached = device->attach(resource);
        started = attached && device->start(resource);
    }
    IOLog("A14 input: %s resource=%u attached=%u started=%u\n", product, unsigned(resource != nullptr), unsigned(attached), unsigned(started));
    if (!started && device) {
        if (attached) device->detach(resource);
        OSSafeReleaseNULL(device);
    }
    OSSafeReleaseNULL(resource);
    return device;
}

A14InputDevice *publish(const uint8_t *descriptor, uint32_t length, const char *product, uint16_t vendor, uint16_t id)
{
    return publish(descriptor, length, product, vendor, id, [](A14InputDevice &) {});
}

// What macOS built on top of a device: the interface, the event driver and its clients. DebugState says how long ago the event
// driver last took a report.
void logChain(const char *name, IORegistryEntry *device)
{
    for (IORegistryEntry *entry = device; entry; entry = entry->getChildEntry(gIOServicePlane)) {
        OSObject *debug = entry->metaCast("IOHIDEventDriver") ? entry->copyProperty("DebugState") : nullptr;
        OSSerialize *text = debug ? OSSerialize::withCapacity(256) : nullptr;
        IOLog("A14 input: %s chain %s state=%llx %s\n", name, entry->getMetaClass()->getClassName(),
              OSDynamicCast(IOService, entry) ? static_cast<IOService *>(entry)->getState() : 0ULL,
              text && debug->serialize(text) ? text->text() : "");
        OSSafeReleaseNULL(text);
        OSSafeReleaseNULL(debug);
    }
}

// What Settings > Trackpad says about the right button. macOS gives its choices to the trackpad's driver or to a child of it.
__attribute__((noinline, cold, minsize)) bool readClicks(IORegistryEntry *device, a14::ClickRule &rule)
{
    const char *const names[] = {"TrackpadUserPreferences", "MultitouchPreferences"};     // the first counts, as for the recognizer
    unsigned depth = 0;
    for (IORegistryEntry *entry = device; entry && depth < 8; entry = entry->getChildEntry(gIOServicePlane), ++depth) {
        for (const char *name : names) {
            OSObject *held = entry->copyProperty(name);
            OSDictionary *choices = OSDynamicCast(OSDictionary, held);
            const auto number = [&](const char *key, int none) -> int {
                OSObject *value = choices ? choices->getObject(key) : nullptr;
                if (OSNumber *n = OSDynamicCast(OSNumber, value)) return int(n->unsigned32BitValue());
                OSBoolean *b = OSDynamicCast(OSBoolean, value);
                return b ? b->isTrue() : none;
            };
            const int two = number("TrackpadRightClick", -1), corner = number("TrackpadCornerSecondaryClick", -1);
            OSSafeReleaseNULL(held);
            if (two < 0 && corner < 0) continue;
            rule.two = two != 0;
            rule.corner = corner == a14::ClickRule::LeftCorner || corner == a14::ClickRule::RightCorner ? uint8_t(corner) : a14::ClickRule::NoCorner;
            return true;
        }
    }
    return false;
}

struct Worker {
    const Port *port;
    Mmio io, pin;
    uint8_t input[a14::kMaxInput];
    uint8_t descriptor[a14::kMaxReportDescriptor];
};

constexpr uint64_t kInUseUs = 100000;

uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

// Ctrl+Alt+T on the keyboard. Its report: modifiers (control 0 and 4, shift 1 and 5, alt 2 and 6, command 3 and 7), a constant byte,
// six keys. Of the others only the number of keys that are down and the time of the last one are kept, for TypingGuard.
uint32_t padSwitches;
uint64_t lastKeyUs;      // the lowest bit: another key came shortly before it
bool keysHeld;           // in the last report, Shift and the like too
uint32_t shiftTaps;      // asked for by the power button

void watchKeys(const uint8_t *report, uint32_t length, uint64_t us)
{
    static bool held;
    static uint32_t keysDown;
    static uint64_t beforeUs;
    if (length == 9) {
        uint32_t keys = 0;
        for (uint32_t i = 3; i < 9; ++i) keys += report[i] != 0;
        // A key with control, alt or command is a shortcut, often with the other hand on the pad.
        if (keys > keysDown && !(report[1] & 0xdd)) {
            __atomic_store_n(&lastKeyUs, (us & ~1ull) | (us - beforeUs < a14::TypingGuard::kPauseUs), __ATOMIC_RELAXED);
            beforeUs = us;
        }
        keysDown = keys;
        keysHeld = keys || report[1];
    }
    bool now = false;
    for (uint32_t i = 3; length == 9 && i < 9; ++i) now |= report[i] == 0x17;
    now = now && (report[1] & 0x11) && (report[1] & 0x44);
    if (now && !held) __atomic_fetch_add(&padSwitches, 1u, __ATOMIC_RELAXED);
    held = now;
}

// The touchpad's reports on their way to macOS.
class Pad {
    static constexpr uint64_t kPatienceUs = 2000000, kTryAgainUs = 20000000;
    static constexpr unsigned kTries = 5;
    const uint16_t vendor, product;
    a14::TouchpadLayout layout;
    a14::TrackpadFrames frames;
    a14::HeldTouches held;
    a14::TypingGuard guard;
    a14::TouchMouse pointer;
    int choice = -1;                 // of Settings, as the log has it
    a14::PointerCheck check;
    A14InputDevice *trackpad = nullptr, *mouse = nullptr;
    uint64_t lastUs = 0, waitedUs = 0, retryUs = 0;
    unsigned tries = 0;
    uint32_t switches = 0, touchReports = 0, mouseReports = 0, refused = 0;
    uint32_t starts[2] = {};   // of hidd and WindowServer when the trackpad came
    bool avoid = false, asMouse = false, mouseFailed = false, pressed = false, down = false;

    void use(bool plain, const char *why) {
        if (plain == asMouse) return;
        const auto send = [&](const uint8_t *bytes, uint32_t length) { submit(plain ? trackpad : mouse, bytes, length); };
        // Lift the fingers and the button on the side that is left.
        if (plain) { if (trackpad) frames.push(a14::TouchFrame(), lastUs, send); }
        else if (mouse) {
            uint8_t up[a14::TouchMouse::kReport] = {1};
            send(up, sizeof up);
        }
        pointer.reset();
        held.reset();
        pressed = false;
        asMouse = plain;
        IOLog("A14 input: the touchpad is a %s now: %s\n", plain ? "mouse" : "trackpad", why);
        makeMouse();
    }
    void makeMouse() {
        if (mouse || mouseFailed) return;
        // Its reports come at most every 7.5 ms, twice as often as the pointer's acceleration curve expects.
        matchEventDriver(vendor, product, 0x1e000);
        mouse = publish(a14::TouchMouse::descriptor, sizeof a14::TouchMouse::descriptor, "Zenbook Touchpad (mouse)", vendor, product);
        mouseFailed = !mouse;
    }
    void toTrackpad(const a14::TouchFrame &frame, uint64_t us) {
        frames.push(frame, us, [&](const uint8_t *out, uint32_t n) { submit(trackpad, out, n); });
    }
    void submit(A14InputDevice *device, const uint8_t *bytes, uint32_t length) {
        uint8_t copy[a14::kMaxInput];
        if (!device || length > sizeof copy) return;
        memcpy(copy, bytes, length);
        if (device->submit(copy, length) != kIOReturnSuccess) ++refused;
    }
    // hidd and WindowServer read the trackpad, and no input works without them. When one of them keeps restarting, take the trackpad
    // away: it is the likely reason.
    void watchReaders() {
        for (unsigned i = 0; trackpad && i < 2; ++i) {
            if (__atomic_load_n(&yoga_gui_starts[i], __ATOMIC_RELAXED) - starts[i] < 3) continue;
            use(true, i ? "WindowServer keeps restarting" : "hidd keeps restarting");
            (void)trackpad->terminate();
            OSSafeReleaseNULL(trackpad);
        }
    }

public:
    Pad(const a14::TouchpadLayout &l, uint16_t v, uint16_t p) : vendor(v), product(p), layout(l), frames(l.width, l.height), held(l.width, l.height) {
        pointer.rule.width = int32_t(l.width);
        pointer.rule.height = int32_t(l.height);
    }

    void start(bool touchMode) {
        for (unsigned i = 0; i < 2; ++i) starts[i] = __atomic_load_n(&yoga_gui_starts[i], __ATOMIC_RELAXED);
        // The IDs of a MacBook Air's built-in trackpad, which Apple's driver and macOS know.
        if (touchMode && matchTrackpadDriver(0x05ac, 0x0281))
            trackpad = publish(a14::TrackpadFrames::descriptor, sizeof a14::TrackpadFrames::descriptor, "Zenbook Touchpad",
                               0x05ac, 0x0281, [&](A14InputDevice &d) { d.makeTrackpad(layout.width, layout.height); });
        if (trackpad) makeMouse();
        else use(true, "no trackpad device");
    }
    void report(const uint8_t *bytes, uint32_t length, uint64_t us) {
        const uint64_t gap = us - lastUs;
        lastUs = us;
        const uint32_t asked = __atomic_load_n(&padSwitches, __ATOMIC_RELAXED);
        if (asked != switches) {
            switches = asked;
            avoid = !asMouse;
            retryUs = 0;
            check.reset();
            waitedUs = kPatienceUs;
        } else if (retryUs && us >= retryUs) {
            retryUs = 0;
            avoid = false;
            check.reset();
        }
        a14::TouchFrame frame;
        if (!a14::readTouches(layout, bytes, length, frame)) {
            // Still in, or back in, the mode that it starts in.
            ++mouseReports;
            use(true, "it reports motion, not fingers");
            pointer.motion(layout, bytes, length);
            return;
        }
        ++touchReports;
        if (frame.button && !down) __atomic_fetch_add(&a14_pad_presses, 1u, __ATOMIC_RELAXED);
        down = frame.button;
        const uint64_t key = __atomic_load_n(&lastKeyUs, __ATOMIC_RELAXED);
        const uint32_t before = guard.touches;
        guard.filter(frame, us, key & ~1ull, key & 1);
        // Its bytes after the five contacts may hold the size of a palm.
        if (guard.touches != before && guard.touches <= 12) logBytes("touchpad", "while typing", bytes, length);
        const bool wanted = trackpad && trackpad->framesWanted();
        if (!wanted && gap < 100000) waitedUs += gap;
        if (!avoid && wanted) use(false, "macOS wants its frames");
        else if (avoid) use(true, "chosen on the keyboard");
        else if (waitedUs >= kPatienceUs) use(true, "macOS has not asked for frames");
        if (asMouse) { pointer.touches(frame); return; }
        if (!wanted) return;
        if (!mouse) toTrackpad(frame, us);
        else {
            // Apple's trackpad driver takes no clicks from the frames, so the mouse has the button, and the motion while it is down.
            if (frame.button && !pressed) {
                pointer.reset();
                clicks();
            }
            if (frame.button || pressed) pointer.touches(frame);
            pressed = frame.button;
            toTrackpad(held.follow(frame, us), us);
        }
        const uint32_t pictures = native_legacy_swapstat[11];
        if (pictures) check.push(frame, pictures, us);
        if (check.ignored()) {
            avoid = true;
            // Perhaps the desktop was not there yet, or the screen had a
            // reason to stand still. Without the trackpad there are no gestures, so it gets more chances, after 20 s, 80 s, 5 min, 21 min and 85 min.
            retryUs = tries < kTries ? us + (kTryAgainUs << 2 * tries) : 0;
            ++tries;
            use(true, "the pointer did not follow");
        }
    }
    // Before each press, so that a change in Settings counts at once.
    void clicks() {
        a14::ClickRule rule = pointer.rule;
        const bool known = readClicks(trackpad, rule);
        const int now = known ? rule.corner << 1 | rule.two : -2;
        if (now != choice) IOLog("A14 input: right click known=%u two fingers=%u corner=%u\n", unsigned(known), unsigned(rule.two), rule.corner);
        choice = now;
        pointer.rule = rule;
    }
    // Sends what the mouse still holds back. Call often.
    void tick(uint64_t us) {
        watchReaders();
        a14::TouchFrame frame;
        if (!asMouse && held.waiting(us, frame)) toTrackpad(frame, us);
        uint8_t out[a14::TouchMouse::kReport];
        if (mouse && pointer.report(us, out)) submit(mouse, out, sizeof out);
    }
    void log() const {
        IOLog("A14 input: touchpad as=%s wanted=%u touch=%u motion=%u frames=%u skipped=%u refused=%u strokes=%u/%u switches=%u presses=%u palms=%u while typing=%u/%u\n",
              asMouse ? "mouse" : "trackpad", unsigned(trackpad && trackpad->framesWanted()), touchReports, mouseReports, frames.frames,
              frames.skipped, refused, check.moved, check.still, switches, __atomic_load_n(&a14_pad_presses, __ATOMIC_RELAXED), held.palms, guard.touches,
              guard.presses);
    }
    A14InputDevice *device() const { return trackpad; }
    A14InputDevice *button() const { return mouse; }
    void logChains() const {
        if (trackpad) logChain("trackpad", trackpad);
        if (mouse) logChain("mouse", mouse);
    }
};

// The keyboard's light and its key. a14-keyboard-light=0 leaves both alone.
class Light {
    A14InputDevice *device = nullptr, *keys = nullptr;
    a14::LightKey key;
    uint32_t pressed = 0, sent = 0, failed = 0, told = 0;
public:
    // The keys' device goes to the kernel's event driver with the keyboard's own IDs, which matchEventDriver() has seen.
    bool start(uint16_t vendor, uint16_t product) {
        unsigned mode = 1;
        if (PE_parse_boot_argn("a14-keyboard-light", &mode, sizeof mode) && !mode) return false;
        // Apple's ID, or macOS does not look at it. The product is none of Apple's, for which macOS would expect other units.
        device = publish(a14::KeyLight::descriptor, sizeof a14::KeyLight::descriptor, "Zenbook Keyboard Light", 0x05ac, 0x0a14,
                         [](A14InputDevice &d) { d.makeLight(keyLight); });
        if (!device) return false;
        keys = publish(a14::LightKey::descriptor, sizeof a14::LightKey::descriptor, "Zenbook Keyboard Light Keys", vendor, product,
                       [](A14InputDevice &d) { d.makeLightKeys(); });
        __atomic_store_n(&keyLightServed, 1u, __ATOMIC_RELEASE);
        return true;
    }
    // presses counts F4. send() as in KeyLight::tick. Call often.
    template<class Send> void tick(uint64_t us, uint32_t presses, Send send) {
        if (!device) return;
        if (presses != pressed) { pressed = presses; key.press(keyLight); }
        key.tick(us, keyLight, [&](uint8_t bits) {
            uint8_t report[2] = {1, bits};
            if (keys) (void)keys->submit(report, sizeof report);
        });
        bool good = true;
        if (!keyLight.tick(us, [&](const uint8_t *bytes, uint32_t count) { return good = send(bytes, count); })) return;
        ++(good ? sent : failed);
        if (told < 40) {
            ++told;
            IOLog("A14 input: keyboard light level=%u wanted=%u sent=%u failed=%u presses=%u alone=%u\n", keyLight.showing(),
                  keyLight.wanted(), sent, failed, pressed, key.alone);
        }
    }
    A14InputDevice *lamp() const { return device; }
    A14InputDevice *buttons() const { return keys; }
    uint32_t alone() const { return key.alone; }
};

// Asks the device for its fingers instead of a mouse's motion.
bool touchpadMode(a14::HidI2c<Mmio> &hid, const a14::TouchpadLayout &layout)
{
    const uint8_t touchpad = 3;
    uint8_t mode = 0xff, on = 0xff;
    const bool set = hid.setFeature(layout.modeId, &touchpad, 1);
    const bool enabled = !layout.switchId || hid.setFeature(layout.switchId, &layout.switchValue, 1);
    (void)hid.getFeature(layout.modeId, &mode, 1);
    if (layout.switchId) (void)hid.getFeature(layout.switchId, &on, 1);
    IOLog("A14 input: touchpad mode set=%u/%u now=%x switches=%x\n", unsigned(set), unsigned(enabled), mode, on);
    return set;
}

void serve(Worker &w)
{
    const Port &port = *w.port;
    a14::GeniI2c<Mmio> bus(w.io);
    a14::HidI2c<Mmio> hid(bus, port.address);
    const auto asserted = [&] { return !(w.pin.read(4) & 1); };
    bool found = false;
    for (unsigned tries = 0; tries < 5 && !found; ++tries) {
        if (tries) IOSleep(1000);
        const bool ready = bus.init();
        const bool answered = ready && hid.fetch(1);
        bool powered = false, reset = false, answer = false, read = false;
        if (answered) {
            powered = hid.powerOn();
            IOSleep(60);
            reset = powered && hid.reset();
            // The device pulls the line low when its reset is over, and expects the empty answer to be read.
            for (unsigned i = 0; reset && i < 250 && !answer; ++i) {
                answer = asserted();
                if (!answer) IOSleep(4);
            }
            if (answer) (void)hid.input(w.input);
            (void)hid.powerOn();
            read = reset && hid.reportDescriptor(w.descriptor);
        }
        found = read;
        IOLog("A14 input: %s try=%u engine=%u fw=%08x off=%x hid=%u power=%u reset=%u/%u map=%u status=%08x fail=%u/%u faults=%u\n",
              port.name, tries, unsigned(ready), bus.firmware, bus.disabled, unsigned(answered), unsigned(powered), unsigned(reset),
              unsigned(answer), unsigned(read), bus.lastStatus, bus.failures, bus.timeouts, w.io.faults);
        IOLog("A14 input: %s id=%04x:%04x len=%u ver=%x map=%u@%x in=%u@%x out=%u@%x cmd=%x data=%x\n", port.name, hid.hid.vendor,
              hid.hid.product, hid.hid.length, hid.hid.version, hid.hid.reportLength, hid.hid.reportRegister, hid.hid.maxInput,
              hid.hid.inputRegister, hid.hid.maxOutput, hid.hid.outputRegister, hid.hid.commandRegister, hid.hid.dataRegister);
    }
    if (!found) return;
    logBytes(port.name, "map", w.descriptor, hid.hid.reportLength);

    a14::TouchpadLayout layout;
    if (port.mouse) {
        const bool parsed = a14::parseTouchpad(w.descriptor, hid.hid.reportLength, layout);
        IOLog("A14 input: touchpad parsed=%u touch=%x fingers=%u max=%ux%u size=%ux%u mode=%x switch=%x/%x mouse=%x\n", unsigned(parsed),
              layout.touchId, layout.slots, layout.maxX, layout.maxY, layout.width, layout.height, layout.modeId, layout.switchId,
              layout.switchValue, layout.mouseId);
        if (!parsed || !(layout.touches() || layout.mouse())) return;
    }
    Pad pad(layout, hid.hid.vendor, hid.hid.product);
    A14InputDevice *device = nullptr;
    a14::TopRow topRow;
    a14::ShiftTap shift;
    uint32_t answers = 0;
    Light light;
    if (port.mouse) pad.start(layout.touches() && touchpadMode(hid, layout));
    else {
        matchEventDriver(hid.hid.vendor, hid.hid.product);
        device = publish(w.descriptor, hid.hid.reportLength, port.product, hid.hid.vendor, hid.hid.product);
        if (!device) return;
        // Linux greets ASUS keyboards like this (hid-asus.c, asus_kbd_init), which turns their special keys on.
        static const uint8_t greeting[15] = {'A', 'S', 'U', 'S', ' ', 'T', 'e', 'c', 'h', '.', 'I', 'n', 'c', '.', 0};
        const bool greeted = hid.hid.vendor == 0x0b05 && hid.setHighFeature(0x5a, greeting, sizeof greeting);
        // A14TopRow.h swaps the top row, so the keyboard itself has to send the F keys first (asus_kbd_set_fn_lock).
        static const uint8_t functionKeysFirst[15] = {0xd0, 0x4e, 0};
        const bool chosen = greeted && hid.setHighFeature(0x5a, functionKeysFirst, sizeof functionKeysFirst);
        IOLog("A14 input: keyboard greeted=%u top row=%u\n", unsigned(greeted), unsigned(chosen));
        topRow.light = greeted && light.start(hid.hid.vendor, hid.hid.product);
    }

    uint32_t reads = 0, sent = 0, empty = 0, failed = 0, refused = 0, bad = 0, shown = 0, told = ~0u;
    // The time between reports while the device is in use, which shows whether a rough pointer starts here.
    uint32_t gaps = 0, gapMost = 0;
    uint64_t gapSum = 0, lastUs = 0;
    AbsoluteTime next;
    clock_interval_to_deadline(10, kSecondScale, &next);
    for (;;) {
        if (asserted()) {
            ++reads;
            const uint64_t us = nowUs();
            if (us - lastUs < kInUseUs) {
                const uint32_t gap = uint32_t(us - lastUs);
                ++gaps;
                gapSum += gap;
                if (gap > gapMost) gapMost = gap;
            }
            lastUs = us;
            const int length = hid.input(w.input);
            if (length > 0) {
                bad = 0;
                // The keyboard's reports are what someone types, so only the touchpad's are ever logged.
                if (port.mouse) {
                    if (shown < 12) { ++shown; logBytes(port.name, "report", w.input + 2, uint32_t(length)); }
                    pad.report(w.input + 2, uint32_t(length), us);
                } else {
                    watchKeys(w.input + 2, uint32_t(length), us);
                    if (length == 9) shift.reported();
                    topRow.take(w.input + 2, uint32_t(length), [&](const uint8_t *report, uint32_t bytes) {
                        ++(device->submit(const_cast<uint8_t *>(report), bytes) == kIOReturnSuccess ? sent : refused);
                    });
                }
            } else {
                ++(length ? failed : empty);
                // A line stuck low must not keep a core busy.
                if (++bad > 20) IOSleep(100);
            }
        } else IOSleep(nowUs() - lastUs < 5 * kInUseUs ? 1 : 4);
        if (!port.mouse) shift.step(__atomic_load_n(&shiftTaps, __ATOMIC_RELAXED), keysHeld, nowUs(), [&](uint8_t *report, uint32_t bytes) {
            (void)device->submit(report, bytes);
        });
        if (port.mouse) pad.tick(nowUs());
        else light.tick(nowUs(), topRow.lightPresses, [&](const uint8_t *bytes, uint32_t count) {
            uint8_t data[a14::KeyLight::kReport] = {};
            memcpy(data, bytes, count);
            const bool taken = hid.setHighFeature(0x5a, data, sizeof data);
            // What the keyboard says about it, for the log. A greeting comes back as it was. This report has no keys in it.
            if (answers < 9) {
                ++answers;
                const uint8_t sentFirst = data[0];
                const bool answered = hid.getHighFeature(0x5a, data, sizeof data);
                IOLog("A14 input: keyboard light command %02x taken=%u answered=%u\n", sentFirst, unsigned(taken), unsigned(answered));
                if (answered) logBytes(port.name, "light answer", data, 16);
            }
            return taken;
        });
        if (mach_absolute_time() >= next) {
            clock_interval_to_deadline(30, kSecondScale, &next);
            if (told != reads) {
                if (told == ~0u || !told) {
                    if (port.mouse) pad.logChains();
                    else logChain(port.name, device);
                }
                told = reads;
                IOLog("A14 input: %s reads=%u sent=%u empty=%u failed=%u refused=%u bus=%u/%u status=%08x faults=%u\n",
                      port.name, reads, sent, empty, failed, refused, bus.failures, bus.timeouts, bus.lastStatus,
                      w.io.faults + w.pin.faults);
                if (port.mouse) pad.log();
                IOLog("A14 input: %s in use: %u gaps, %u us on average, %u us at most\n", port.name, gaps,
                      gaps ? uint32_t(gapSum / gaps) : 0, gapMost);
                gaps = gapMost = 0;
                gapSum = 0;
            }
        }
    }
}

void worker(void *context, wait_result_t)
{
    Worker *w = static_cast<Worker *>(context);
    serve(*w);
    IOLog("A14 input: %s stopped\n", w->port->name);
    IOFreeType(w, Worker);
    thread_terminate(current_thread());
}

// One finger that crosses a simulated pad in 400 ms, then lifts. With a press, the button is down in the middle.
void stroke(Pad &pad, uint16_t &scan, bool press = false)
{
    for (unsigned i = 0; i <= 50; ++i) {
        const uint16_t x = uint16_t(100 + 16 * i);
        uint8_t report[9] = {4, uint8_t(i < 50 ? press && i >= 10 && i < 40 ? 7 : 3 : 0), uint8_t(x), uint8_t(x >> 8), 0x2c, 1, 1,
                             uint8_t(scan), uint8_t(scan >> 8)};
        pad.report(report, sizeof report, nowUs());
        pad.tick(nowUs());
        scan = uint16_t(scan + 80);
        IOSleep(8);
    }
}

// Whether the light follows F4 with macOS's keys, whose events this reads as hidd does, and without an answer. The emulator has no such
// keyboard, so what would be sent to it is kept here.
void testLight()
{
    Light light;
    const bool made = light.start(0x0b05, 0x0220);
    struct Heard { uint32_t up, down, other; } heard = {};
    IOHIDEventService *service = nullptr;
    // One slow core has the keys' driver ready after 3 s or more.
    for (unsigned i = 0; i < 60 && !service; ++i) {
        IOSleep(250);
        for (IORegistryEntry *e = light.buttons(); e && !service; e = e->getChildEntry(gIOServicePlane))
            if (e->metaCast("IOHIDEventService")) service = static_cast<IOHIDEventService *>(e);
    }
    IOSleep(1000);
    logChain("light", light.lamp());
    logChain("light keys", light.buttons());
    const auto hear = [](OSObject *, OSObject *, void *context, OSObject *object, IOOptionBits) {
        Heard &h = *static_cast<Heard *>(context);
        IOHIDEvent *event = object && object->metaCast("IOHIDEvent") ? static_cast<IOHIDEvent *>(object) : nullptr;
        if (!event || event->getType() != 3 || !event->getIntegerValue(3 << 16 | 2, 0)) return;   // a key going down
        const uint32_t page = uint32_t(event->getIntegerValue(3 << 16, 0)), usage = uint32_t(event->getIntegerValue(3 << 16 | 1, 0));
        ++(page != 0xff ? h.other : usage == 8 ? h.up : usage == 9 ? h.down : h.other);
    };
    const bool listens = service && service->open(light.buttons(), 0, &heard, +hear);
    uint8_t last[4] = {};
    uint32_t presses = 0, starts = 0;
    const auto run = [&](unsigned ms) {
        for (unsigned i = 0; i < ms; i += 4) {
            light.tick(nowUs(), presses, [&](const uint8_t *bytes, uint32_t count) {
                if (count == 4) memcpy(last, bytes, 4); else ++starts;
                return true;
            });
            IOSleep(4);
        }
    };
    const auto tell = [&](const uint8_t *bytes, uint32_t count) {
        IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, count, kIODirectionOut);
        const IOReturn result = report && light.lamp() ? light.lamp()->setReport(report, kIOHIDReportTypeFeature, bytes[0]) : kIOReturnError;
        OSSafeReleaseNULL(report);
        return result;
    };
    const bool chosen = keyLight.chosen();   // corebrightnessd was here first
    static const uint8_t two[] = {1, 0x81, 2, 0, 0, 0, 0, 0, 0}, on[] = {3, 1, 0, 0, 0, 0};
    const IOReturn a = tell(two, sizeof two), b = tell(on, sizeof on);
    run(300);
    const uint8_t set = last[3];
    ++presses;
    run(3000);
    const uint8_t next = last[3];
    ++presses;
    run(3000);
    const uint8_t off = last[3];
    IOLog("A14 input test: keyboard light %s: made=%u macOS was here=%u set=%x/%x level=%u, F4 %u %u, starts=%u listens=%u up=%u down=%u other=%u alone=%u\n",
          made && !a && !b && set == 2 && next == 3 && !off && listens && heard.up && heard.down && !heard.other ? "PASS" : "FAIL", unsigned(made),
          unsigned(chosen), a, b, set, next, off, starts, unsigned(listens), heard.up, heard.down, heard.other, light.alone());
}

// Whether a tap of Shift comes out of the keyboard's event driver as one key down and up, and nothing else.
void testShift(A14InputDevice *keys)
{
    struct Heard { uint32_t down, up, other; } heard = {};
    IOHIDEventService *service = nullptr;
    for (IORegistryEntry *e = keys; e && !service; e = e->getChildEntry(gIOServicePlane))
        if (e->metaCast("IOHIDEventService")) service = static_cast<IOHIDEventService *>(e);
    const auto hear = [](OSObject *, OSObject *, void *context, OSObject *object, IOOptionBits) {
        Heard &h = *static_cast<Heard *>(context);
        IOHIDEvent *event = object && object->metaCast("IOHIDEvent") ? static_cast<IOHIDEvent *>(object) : nullptr;
        if (!event || event->getType() != 3) return;
        const bool shift = event->getIntegerValue(3 << 16, 0) == 7 && event->getIntegerValue(3 << 16 | 1, 0) == 0xe1;
        ++(!shift ? h.other : event->getIntegerValue(3 << 16 | 2, 0) ? h.down : h.up);
    };
    const bool listens = service && service->open(keys, 0, &heard, +hear);
    a14::ShiftTap shift;
    a14_keyboard_tap();
    for (unsigned i = 0; i < 100; ++i) {
        shift.step(__atomic_load_n(&shiftTaps, __ATOMIC_RELAXED), false, nowUs(), [&](uint8_t *report, uint32_t bytes) { (void)keys->submit(report, bytes); });
        IOSleep(4);
    }
    IOLog("A14 input test: Shift %s: listens=%u down=%u up=%u other=%u\n", heard.down == 1 && heard.up == 1 && !heard.other ? "PASS" : "FAIL",
          unsigned(listens), heard.down, heard.up, heard.other);
    if (listens) service->close(keys, 0);
}

// Reads the pointer events that a device's event driver sends, as hidd does.
struct Listener {
    static constexpr uint32_t kPointer = 17, kButtonMask = kPointer << 16 | 3;
    IOHIDEventService *service = nullptr;
    uint32_t events = 0, downs = 0, ups = 0, buttons = 0, drags = 0;

    static void heard(OSObject *, OSObject *, void *context, OSObject *object, IOOptionBits) {
        Listener &l = *static_cast<Listener *>(context);
        if (!object || !object->metaCast("IOHIDEvent")) return;
        IOHIDEvent *event = static_cast<IOHIDEvent *>(object);
        if (event->getType() != kPointer) return;
        const uint32_t now = uint32_t(event->getIntegerValue(kButtonMask, 0));
        ++l.events;
        l.downs += now && !l.buttons;
        l.ups += !now && l.buttons;
        l.drags += now && now == l.buttons;
        l.buttons = now;
    }
    bool open(IOService *device, IOService *client) {
        for (IORegistryEntry *e = device; e && !service; e = e->getChildEntry(gIOServicePlane))
            if (e->metaCast("IOHIDEventService")) service = static_cast<IOHIDEventService *>(e);
        return service && service->open(client, 0, this, &Listener::heard);
    }
};

void testTouchpad()
{
    a14::TouchpadLayout layout;
    layout.touchId = 4; layout.slots = 1; layout.modeId = 3; layout.maxX = 1000; layout.maxY = 600; layout.width = 12420; layout.height = 7560;
    layout.slot[0].confidence = {0, 1}; layout.slot[0].tip = {1, 1}; layout.slot[0].id = {4, 4};
    layout.slot[0].x = {8, 16}; layout.slot[0].y = {24, 16}; layout.count = {40, 8}; layout.scan = {48, 16};
    layout.button = {2, 1};
    Pad pad(layout, 0x093a, 0x3011);
    pad.start(true);
    IOSleep(4000);
    pad.logChains();
    uint16_t scan = 0;
    for (unsigned i = 0; i < 6; ++i) stroke(pad, scan);   // nobody asks for frames: becomes a mouse after two seconds
    IOSleep(1000);
    pad.log();
    static const uint8_t want[2] = {2, 1};
    IOBufferMemoryDescriptor *ask = IOBufferMemoryDescriptor::withBytes(want, sizeof want, kIODirectionOut);
    if (ask && pad.device()) (void)pad.device()->setReport(ask, kIOHIDReportTypeFeature, 2);
    OSSafeReleaseNULL(ask);
    // Two clicks as a trackpad and one as a mouse, each with a drag, must come out of the mouse's event driver.
    Listener listener;
    const bool listens = pad.button() && listener.open(pad.button(), pad.button());
    for (unsigned i = 0; i < 2; ++i) stroke(pad, scan, true);
    const Listener first = listener;
    for (unsigned i = 0; i < 3; ++i) stroke(pad, scan);   // until three strokes changed no picture
    stroke(pad, scan, true);
    const bool passed = listens && first.downs == 2 && first.ups == 2 && first.drags >= 20 && listener.downs == 3 && listener.ups == 3;
    IOLog("A14 input test: clicks %s: listens=%u as trackpad down=%u up=%u drag=%u of %u, then as mouse down=%u up=%u of %u\n",
          passed ? "PASS" : "FAIL", unsigned(listens), first.downs, first.ups, first.drags, first.events, listener.downs, listener.ups,
          listener.events);
    pad.log();
    pad.logChains();
    __atomic_fetch_add(&yoga_gui_starts[0], 3u, __ATOMIC_RELAXED);
    pad.tick(nowUs());
    IOSleep(3000);
    OSDictionary *match = IOService::serviceMatching("AppleMultitouchDevice");
    OSIterator *left = match ? IOService::getMatchingServices(match) : nullptr;
    IOLog("A14 input test: trackpads after hidd's restarts=%u\n", unsigned(left && left->getNextObject()));
    OSSafeReleaseNULL(left);
    OSSafeReleaseNULL(match);
    pad.logChains();
}

// a14-input=2, for the emulator, which has neither device: publishes a keyboard, a mouse and a touchpad and sends each some reports.
void selfTest()
{
    static const uint8_t keyboard[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x02, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
        0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x03, 0x19, 0x00, 0x29, 0xa4, 0x15, 0x00, 0x26, 0xa4, 0x00, 0x95,
        0x06, 0x75, 0x08, 0x81, 0x00, 0xc0};
    static const uint8_t mouse[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x15, 0x00,
        0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81,
        0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0};
    matchEventDriver(0x0b05, 0x0220);
    matchEventDriver(0x04f3, 0x3315);
    A14InputDevice *keys = publish(keyboard, sizeof keyboard, "Test Keyboard", 0x0b05, 0x0220);
    A14InputDevice *pointer = publish(mouse, sizeof mouse, "Test Mouse", 0x04f3, 0x3315);
    IOSleep(3000);
    uint8_t press[] = {2, 0, 0, 4, 0, 0, 0, 0, 0}, release[] = {2, 0, 0, 0, 0, 0, 0, 0, 0}, move[] = {2, 0, 5, 0xfb};
    const IOReturn a = keys ? keys->submit(press, sizeof press) : kIOReturnNoDevice;
    const IOReturn b = keys ? keys->submit(release, sizeof release) : kIOReturnNoDevice;
    const IOReturn c = pointer ? pointer->submit(move, sizeof move) : kIOReturnNoDevice;
    IOLog("A14 input test: key=%x/%x move=%x\n", a, b, c);
    logChain("test", keys);
    logChain("test", pointer);
    if (keys) testShift(keys);
    testLight();
    testTouchpad();
}

void setup(void *mode, wait_result_t)
{
    if (registerClass()) {
        if (reinterpret_cast<uintptr_t>(mode) == 2) selfTest();
        else {
            // After the desktop's own start, so that a fault here cannot cost the picture.
            IOSleep(15000);
            for (const Port &port : kPorts) {
                IOLog("A14 input: %s start\n", port.name);
                Worker *w = powerPort(port) ? IOMallocType(Worker) : nullptr;
                if (!w) continue;
                w->port = &port;
                w->io.base = mapPage(port.engine, 0x4000);
                setupPins(port, w->pin);
                thread_t thread = nullptr;
                if (w->io.base && w->pin.base && kernel_thread_start(worker, w, &thread) == KERN_SUCCESS) thread_deallocate(thread);
                else IOFreeType(w, Worker);
            }
            if (powerPort(kFanPort)) {
                Mmio none;
                setupPins(kFanPort, none);
                a14_heat_bus(mapPage(kFanPort.engine, 0x4000));
            }
        }
    }
    thread_terminate(current_thread());
}

}  // namespace

// A tap of Shift, for the screen (A14PowerButton.h). The keyboard's thread does it.
extern "C" void a14_keyboard_tap(void) { __atomic_fetch_add(&shiftTaps, 1u, __ATOMIC_RELAXED); }

extern "C" void a14_input_probe(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("a14-input", &mode, sizeof mode) || mode < 1 || mode > 2) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(setup, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
