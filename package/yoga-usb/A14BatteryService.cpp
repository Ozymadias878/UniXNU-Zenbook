// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery for macOS: an IOPMPowerSource, which powerd finds by its class and reads whenever it says that it changed. The readings come from
// A14Audio.cpp, which has the link to the audio processor. After UniXNU-sheng ShengBattery.cpp.
// Boot argument a14-battery: 0 off, 3 without the USB-C ports (A14PortTalk.h), 4 without the vote for the supply bob1 (A14Audio.cpp), 2 is
// the emulator's test with a made-up battery, else on.
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "A14Battery.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void a14_battery_classes(void) __asm__("__GLOBAL__sub_I_A14BatteryService.cpp");
bool a14_battery_wanted(void);
bool a14_battery_ports(void);
void a14_battery_took(const a14::BatteryReading *reading, const char *model);
void a14_shut_down(const char *why);                        // A14Heat.cpp
void a14_cpu_on_battery(bool yes);               // A14CpuPower.cpp
}

class A14Battery final : public IOPMPowerSource {
    OSDeclareDefaultStructors(A14Battery)
    A14_RARE void put(const char *name, OSObject *value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        if (key && value) setPSProperty(key, value);
        OSSafeReleaseNULL(key);
        OSSafeReleaseNULL(value);
    }
    A14_RARE void number(const char *name, int value) { put(name, OSNumber::withNumber((unsigned long long)(long long)value, 32)); }
    A14_RARE void flag(const char *name, bool value) { put(name, OSBoolean::withBoolean(value)); }
public:
    A14_RARE void publish(const a14::BatteryReading &r, const char *model) {
        setBatteryInstalled(true);
        setExternalConnected(r.external);
        setExternalChargeCapable(r.external);
        flag("AppleRawExternalConnected", r.external);      // powerd lets the shown level rise only with this
        setIsCharging(r.charging);
        flag(kIOPMFullyChargedKey, r.full);
        setAtWarnLevel(!r.external && r.percent <= 10);
        setAtCriticalLevel(!r.external && r.percent <= a14::LowBattery::kPercent);
        setCurrentCapacity(unsigned(r.percent));
        setMaxCapacity(100);
        setVoltage(unsigned(r.millivolts));
        setAmperage(r.milliamps);
        setCycleCount(unsigned(r.cycles));
        setTimeRemaining(r.minutes < 0 ? 0xffff : r.minutes);
        number("InstantAmperage", r.milliamps);
        if (r.warm) number(kIOPMPSBatteryTemperatureKey, r.centidegrees);
        number("AppleRawCurrentCapacity", r.nowMah);
        number("AppleRawMaxCapacity", r.fullMah);
        number("NominalChargeCapacity", r.fullMah);
        number(kIOPMPSDesignCapacityKey, r.designMah);
        number("PermanentFailureStatus", 0);
        if (r.health) number("MaximumCapacityPercent", r.health);
        put(kIOPMPSBatteryHealthKey, OSString::withCString(r.health && r.health < 80 ? "Check Battery" : "Good"));
        if (model[0]) put(kIOPMDeviceNameKey, OSString::withCString(model));
        put(kIOPMPSSerialKey, OSString::withCString("A14-BATTERY"));    // powerd wants one; the real one stays out of macOS
        if (OSDictionary *adapter = OSDictionary::withCapacity(1)) {
            if (OSNumber *family = OSNumber::withNumber(uint32_t(r.external ? kIOPSFamilyCodeUSBCPD : kIOPSFamilyCodeDisconnected), 32)) {
                adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, family);
                family->release();
            }
            put(kIOPMPSAdapterDetailsKey, adapter);
        }
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(A14Battery, IOPMPowerSource)

namespace {
IOLock *lock;                           // for these three
a14::BatteryReading newest;
char newestModel[32];
bool fresh;
bool testing;

A14_RARE A14Battery *create() {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return nullptr;
    a14_battery_classes();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return nullptr;
    auto *battery = OSTypeAlloc(A14Battery);
    if (battery && battery->init() && battery->attach(IOService::getPlatform())) return battery;
    OSSafeReleaseNULL(battery);
    return nullptr;
}

uint32_t milliseconds() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return uint32_t(ns / 1000000);
}

A14_RARE void serve(void *, wait_result_t) {
    A14Battery *battery = create();
    if (!battery) {
        IOLog("A14 battery: NOT offered to macOS\n");
        thread_terminate(current_thread());
    }
    a14::LowBattery low;
    a14::BatteryReading r = {}, before = {};
    char model[32];
    bool first = true;
    for (;;) {
        IOLockLock(lock);
        while (!fresh) (void)IOLockSleep(lock, &fresh, THREAD_UNINT);
        r = newest;
        memcpy(model, newestModel, sizeof model);
        fresh = false;
        IOLockUnlock(lock);

        battery->publish(r, model);
        if (first) battery->registerService();              // with its values in place
        if (first || r.external != before.external || r.charging != before.charging || r.full != before.full || r.percent != before.percent)
            IOLog("A14 battery: %d%% external=%u charging=%u full=%u, %d mV %d mA %d min, %d of %d mAh (new %d), %d cycles, %d/100 C, raw %x %x %x\n",
                  r.percent, unsigned(r.external), unsigned(r.charging), unsigned(r.full), r.millivolts, r.milliamps, r.minutes, r.nowMah,
                  r.fullMah, r.designMah, r.cycles, r.centidegrees, r.state, r.power, r.source);
        IOPMrootDomain *root = IOService::getPMRootDomain();
        // Until told otherwise the power manager takes it that the charger is connected.
        if (root && (first || r.external != before.external))
            root->receivePowerNotification(r.external ? kIOPMSetACAdaptorConnected | kIOPMSetValue : kIOPMSetACAdaptorConnected);
        const auto what = testing ? low.Nothing : low.step(milliseconds(), r);
        if (what) IOLog("A14 battery: %d%% %d mV, %s\n", r.percent, r.millivolts, what == low.Sleep ? "almost empty, going to sleep" : "empty");
        if (what == low.Sleep && root) root->receivePowerNotification(kIOPMSleepNow);
        if (what == low.ShutDown) a14_shut_down("battery empty");
        before = r;
        first = false;
    }
}

// ---- for the emulator, which has no battery ----
uint32_t told;
A14_RARE IOReturn heard(void *, void *, UInt32 message, IOService *, void *, vm_size_t) {
    if (message == kIOPMMessageBatteryStatusHasChanged) __atomic_fetch_add(&told, 1u, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
A14_RARE int value(IOService *service, const char *name) {
    OSObject *is = service->copyProperty(name);
    auto *number = OSDynamicCast(OSNumber, is);
    const int result = number ? int(number->unsigned32BitValue()) : is == kOSBooleanTrue ? 1 : is == kOSBooleanFalse ? 0 : -99999;
    OSSafeReleaseNULL(is);
    return result;
}
A14_RARE void test(void *, wait_result_t) {
    IOSleep(3000);
    a14::BatteryReading r = {.discharging = true, .warm = true, .percent = 64, .millivolts = 15500, .milliamps = -600, .centidegrees = 2980,
                             .nowMah = 2900, .fullMah = 4500, .designMah = 4600, .cycles = 12, .health = 97, .minutes = 290};
    a14_battery_took(&r, "TEST");
    // As powerd finds it.
    OSDictionary *match = IOService::serviceMatching("IOPMPowerSource");
    IOService *found = match ? IOService::waitForMatchingService(match, 10 * NSEC_PER_SEC) : nullptr;
    OSSafeReleaseNULL(match);
    bool good = found && value(found, "CurrentCapacity") == 64 && value(found, "MaxCapacity") == 100 && value(found, "Amperage") == -600 &&
                !value(found, "ExternalConnected") && !value(found, "IsCharging") && value(found, "BatteryInstalled") == 1 &&
                value(found, "TimeRemaining") == 290 && value(found, "Temperature") == 2980;
    IONotifier *listen = found ? found->registerInterest(gIOGeneralInterest, heard, nullptr, nullptr) : nullptr;
    r.discharging = false;
    r.external = r.charging = true;
    r.percent = 65;
    r.milliamps = 2000;
    r.minutes = -1;
    a14_battery_took(&r, "TEST");
    IOSleep(500);
    good &= listen && told == 1 && value(found, "CurrentCapacity") == 65 && value(found, "ExternalConnected") == 1 &&
            value(found, "IsCharging") == 1 && value(found, "Amperage") == 2000 && value(found, "TimeRemaining") == 0xffff;
    a14_battery_took(&r, "TEST");                           // the same again is no news
    IOSleep(500);
    IOLog("A14 battery test: found=%u told=%u %s\n", unsigned(found != nullptr), told, good && told == 1 ? "PASS" : "FAIL");
    thread_terminate(current_thread());
}

A14_RARE bool run(thread_continue_t what) {
    thread_t thread = nullptr;
    if (kernel_thread_start(what, nullptr, &thread) != KERN_SUCCESS) return false;
    thread_deallocate(thread);
    return true;
}
}  // namespace

static unsigned mode = ~0u;
extern "C" A14_RARE bool a14_battery_wanted(void) {
    mode = 1;
    PE_parse_boot_argn("a14-battery", &mode, sizeof mode);
    return mode == 1 || mode == 3 || mode == 4;
}
extern "C" bool a14_battery_ports(void) { return mode == 1 || mode == 4; }

// From one thread only. The first reading makes the service, so that macOS never sees a battery without values.
extern "C" A14_RARE void a14_battery_took(const a14::BatteryReading *reading, const char *model) {
    a14_cpu_on_battery(!reading->external);
    const bool first = !lock;
    if (first && !(lock = IOLockAlloc())) return;
    IOLockLock(lock);
    newest = *reading;
    strlcpy(newestModel, model, sizeof newestModel);
    fresh = true;
    IOLockWakeup(lock, &fresh, true);
    IOLockUnlock(lock);
    if (first) (void)run(serve);
}

extern "C" A14_RARE void a14_battery_probe(void) {
    unsigned wanted = 1;
    PE_parse_boot_argn("a14-battery", &wanted, sizeof wanted);
    testing = wanted == 2;
    if (testing) (void)run(test);
}
