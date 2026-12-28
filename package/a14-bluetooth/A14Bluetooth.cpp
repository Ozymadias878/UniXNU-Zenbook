// SPDX-License-Identifier: GPL-2.0-only
// The laptop's Bluetooth: the second half of the Wi-Fi chip (WCN6855), on a UART of its own (serial engine 6 of QUP 1). This file supplies
// the power, pins, clocks and interrupt; A14BtUart.h moves the bytes; A14BtTrace.h logs how connections go; UniXNU/QcaBluetooth loads the chip's firmware with Linux's btqca.c and
// hands macOS's own bluetoothd the serial device it expects, /dev/cu.BLTH. After UniXNU-sheng's BluetoothProbe.cpp.
// Wi-Fi goes first, because its failed starts switch off the supply that both halves share. From then on only the Bluetooth half's enable pin
// changes. A byte on the USB drive counts starts that did not survive this: after two, the next start leaves Bluetooth off.
// The UART stays clocked all the time. The chip still sleeps by itself, with the wake bytes of its protocol.
// Boot argument a14-bluetooth: 0 off, 2 the emulator's test (a UART without a chip), 3 also logs the driver's small talk.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "../yoga-usb/A14Rpmh.h"
#include "A14BtClock.h"
#include "A14BtPause.h"
#include "A14BtTrace.h"
#include "A14BtUart.h"
#include "BluetoothFirmware.h"
#include "qbt.h"
#include "qbt_transport.h"

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
extern uint32_t a14_wifi_settled;               // A14Wifi.cpp: 1 Wi-Fi runs, 2 it has given up or is off
void a14_bluetooth_probe(void);
}

// The kernel's __TEXT is nearly full, and little of this runs often.
#define A14_RARE __attribute__((noinline, cold, minsize))

namespace {

constexpr uint32_t kGcc = 0x00100000, kTlmm = 0x0f100000, kUart = 0x00a98000, kInterrupt = 32 + 806;
constexpr unsigned kCts = 56, kRts = 57, kTx = 58, kRx = 59, kEnable = 116, kSupply = 214;
constexpr uint32_t kSpeed = 3000000;
constexpr uint32_t kMarkAt = 28;        // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 1;                 // the mark is kTry << 2 | starts that did not come back
constexpr unsigned kMostFailures = 3, kMostLosses = 20;

struct Window {
    volatile uint32_t *base = nullptr;
    A14_RARE bool open(uint64_t address, uint32_t bytes) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for the life of the kernel
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }
    bool answers(uint32_t reg, uint32_t &value) const { return yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr); }
    // An access that faults gives all ones.
    uint32_t read(uint32_t reg) const { uint32_t value = ~0u; return answers(reg, value) ? value : ~0u; }
    void write(uint32_t reg, uint32_t value) const { (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr); }
    void delay(unsigned us) const { IODelay(us); }
};

struct UartIo {
    volatile uint32_t *base = nullptr;
    IOSimpleLock *guard = nullptr;
    IOInterruptState state = 0;
    uint32_t read(uint32_t reg) const { return base[reg / 4]; }
    void write(uint32_t reg, uint32_t value) const { base[reg / 4] = value; __asm__ volatile("dsb sy" ::: "memory"); }
    void delay(unsigned us) const { IODelay(us); }
    void lock() { const IOInterruptState s = IOSimpleLockLockDisableInterrupt(guard); state = s; }
    void unlock() { const IOInterruptState s = state; IOSimpleLockUnlockEnableInterrupt(guard, s); }
};
using Uart = a14::BtUart<UartIo>;

struct Say {
    __printflike(2, 3) void operator()(const char *format, ...) const {
        char text[256];
        va_list list;
        va_start(list, format);
        (void)vsnprintf(text, sizeof text, format, list);
        va_end(list);
        IOLog("A14 bluetooth: %s\n", text);
    }
};
using Trace = a14::BtTrace<Say>;
struct Between {
    size_t mac(const uint8_t *bytes, size_t count) const;
    void chip(const uint8_t *bytes, size_t count) const;
    void paused(bool classic, bool scan) const
    {
        IOLog("A14 bluetooth: link: searches paused for the new link, classic=%u LE=%u\n", unsigned(classic), unsigned(scan));
    }
    void opening(unsigned plan) const { IOLog("A14 bluetooth: link: opened by plan %u\n", plan); }
};
using Pause = a14::BtPause<Between>;

struct Bluetooth {
    Window gcc, tlmm;
    UartIo io;
    Uart *uart;
    Trace *trace;
    Pause *pause;
    struct qbt *core;
    IOService *radio;
    uint64_t nextTry;
    uint32_t pending, request, ended;
    unsigned mode, failures, losses, strays;
    uint8_t address[6];
    bool found, powered, booting, attached, polling, serving;
};
Bluetooth bt;

A14_RARE void next(const char *what)
{
    // The log gets time to reach the USB drive, so that a step that hangs the machine is its last line.
    IOLog("A14 bluetooth: next: %s\n", what);
    IOSleep(300);
}

uint64_t nowNs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void wake(void *)
{
    __atomic_store_n(&bt.pending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&bt.pending));
}

void waitUntil(void *, uint64_t deadline)
{
    if (__atomic_exchange_n(&bt.pending, 0u, __ATOMIC_ACQ_REL)) return;
    // Zero means at once here and in qbt_core.c. For the kernel it is a wait without an end.
    const uint64_t least = nowNs(nullptr) + 100000;
    if (deadline < least) deadline = least;
    // Without interrupts, and while the chip starts, the thread looks for itself. The engine holds the chip back while nobody looks.
    if (bt.powered && (bt.polling || bt.booting)) {
        const uint64_t soon = nowNs(nullptr) + 1000000;
        if (deadline > soon) deadline = soon;
    }
    if (deadline == UINT64_MAX) (void)assert_wait(reinterpret_cast<event_t>(&bt.pending), THREAD_UNINT);
    else {
        uint64_t at = 0;
        nanoseconds_to_absolutetime(deadline, &at);
        (void)assert_wait_deadline(reinterpret_cast<event_t>(&bt.pending), THREAD_UNINT, at);
    }
    if (__atomic_exchange_n(&bt.pending, 0u, __ATOMIC_ACQ_REL)) (void)clear_wait(current_thread(), THREAD_AWAKENED);
    else (void)thread_block(THREAD_CONTINUE_NULL);
}

void fired(void *)
{
    bool handled = false;
    if (bt.uart->service(&handled)) wake(nullptr);
    if (handled) bt.strays = 0;
    else if (++bt.strays == 1000) {
        // A line that nothing here can quiet would keep this core for good.
        (void)armcpu_spi_mask(kInterrupt, true);
        bt.polling = true;
        wake(nullptr);
    }
}

// ---- What QcaBluetooth asks of the board ----

void *allocate(void *, size_t bytes) { return IOMallocData(bytes); }
void release(void *, void *memory, size_t bytes) { IOFreeData(memory, bytes); }
size_t writeUart(void *, const uint8_t *bytes, size_t count)
{
    return bt.uart->write(bytes, count > Uart::kMostTx ? Uart::kMostTx : uint32_t(count));
}
bool drained(void *) { return bt.uart->drained(); }
int setFlow(void *, bool on) { bt.uart->setFlow(on); return 0; }
A14_RARE int setRate(void *, uint32_t bits)
{
    if (!bt.uart->stop()) return -ETIMEDOUT;
    return bt.uart->rate(bits, a14::BtClock<Window>::kHz) && bt.uart->start() ? 0 : -EIO;
}
// The UART's clock stays on: no pin of this board wakes a stopped one.
int clockVote(void *, bool on) { return on ? 0 : -EBUSY; }
void pump(void *)
{
    (void)bt.uart->service();
    for (;;) {
        const uint8_t *bytes = nullptr;
        const uint32_t count = bt.uart->peek(&bytes);
        const size_t used = count ? qbt_receive(bt.core, bytes, count) : 0;
        if (!used) break;
        bt.uart->taken(uint32_t(used));
    }
    if (bt.uart->broken()) qbt_fail(bt.core, -EIO);
}
size_t Between::mac(const uint8_t *bytes, size_t count) const
{
    const size_t taken = qbt_transport_receive(bytes, uint32_t(count));
    bt.trace->fromChip(bytes, taken);
    return taken;
}
void Between::chip(const uint8_t *bytes, size_t count) const
{
    bt.trace->fromMac(bytes, count);
    if (qbt_transmit(bt.core, bytes, count)) qbt_fail(bt.core, -EIO);
}
size_t toMac(void *, const uint8_t *bytes, size_t count) { return bt.pause->fromChip(bytes, count, nowNs(nullptr)); }
A14_RARE int firmwareGet(void *, const char *name, const uint8_t **data, size_t *size)
{
    uint8_t *bytes = nullptr;
    const int error = a14_bt_firmware_read(name, &bytes, size);
    *data = bytes;
    IOLog("A14 bluetooth: file %s: error %d, %lu bytes\n", name, error, error ? 0ul : (unsigned long)*size);
    return -error;
}
void firmwarePut(void *, const uint8_t *data, size_t size) { IOFreeData(const_cast<uint8_t *>(data), size); }
A14_RARE void say(void *, int level, const char *line) { if (level <= 6 || bt.mode == 3) IOLog("A14 bluetooth: %s\n", line); }

// ---- Power ----

// An egpio pin (bit 11) obeys this processor only while bit 12 is set. level: -1 leaves the output alone.
A14_RARE void pin(unsigned number, uint32_t config, int level)
{
    if (bt.tlmm.read(number * 0x1000) & 1u << 11) config |= 1u << 12;
    if (level >= 0) bt.tlmm.write(number * 0x1000 + 4, level ? 2 : 0);
    bt.tlmm.write(number * 0x1000, config);
}
// TLMM: bits 1:0 pull (1 down, 2 the last level, 3 up), 5:2 function (0 GPIO, 1 the engine's), 8:6 strength, 9 output.
A14_RARE void uartPins(bool engine)
{
    const uint32_t function = engine ? 1u << 2 : 0;
    pin(kCts, function | 2, -1);
    pin(kRts, function | (engine ? 0 : 1), -1);
    pin(kTx, function | (engine ? 0 : 1), -1);
    pin(kRx, function | 3, -1);
}
A14_RARE void logPins(const char *when)
{
    uint32_t v[12];
    unsigned at = 0;
    static constexpr unsigned kPins[] = {kCts, kRts, kTx, kRx, kEnable, kSupply};
    for (unsigned p : kPins) {
        v[at++] = bt.tlmm.read(p * 0x1000);
        v[at++] = bt.tlmm.read(p * 0x1000 + 4);
    }
    IOLog("A14 bluetooth: pins %s cts=%x/%x rts=%x/%x tx=%x/%x rx=%x/%x enable=%x/%x supply=%x/%x\n", when, v[0], v[1], v[2], v[3], v[4], v[5],
          v[6], v[7], v[8], v[9], v[10], v[11]);
}

A14_RARE bool findHardware()
{
    if (bt.found) return true;
    if (bt.mode == 2) {
        // Plain memory in place of the engine's registers: a UART that is there and that nobody answers.
        bt.io.base = static_cast<volatile uint32_t *>(IOMallocZeroData(0x4000));
        if (!bt.io.base) return false;
        bt.io.base[Uart::FwRevision / 4] = 0x200;
        bt.io.base[Uart::HwParam0 / 4] = 16u << 16;
        bt.io.base[Uart::HwParam1 / 4] = 16u << 16;
        return bt.found = true;
    }
    uint32_t value = 0;
    if (!bt.gcc.open(kGcc, 0x60000) || !bt.tlmm.open(kTlmm, 0x100000) || !bt.gcc.answers(0x52008, value) ||
        !bt.tlmm.answers(kEnable * 0x1000, value)) {
        IOLog("A14 bluetooth: this machine has no such hardware\n");
        return false;
    }
    logPins("found");
    if (!(bt.tlmm.read(kSupply * 0x1000 + 4) & 2)) {
        // Wi-Fi is off, or never got as far. The same supplies as in A14Wifi.cpp.
        next("the chip's supplies, which Wi-Fi left off");
        A14Rpmh<Window> rpmh{"A14 bluetooth"};
        if (!rpmh.open()) return false;
        rpmh.rail("ldoi3", 880);
        rpmh.rail("ldoe3", 1200);
        pin(kSupply, 1u << 9, 1);
        IOSleep(150);
    }
    next("the UART's clocks");
    const int step = a14::BtClock<Window>{bt.gcc}.on();
    IOLog("A14 bluetooth: clocks failed at=%d votes=%08x engine=%08x source=%x cmd=%x pll=%08x\n", step, bt.gcc.read(0x52008), bt.gcc.read(0x18764),
          bt.gcc.read(0x18774), bt.gcc.read(0x18770), bt.gcc.read(0));
    if (step) return false;
    next("the UART's registers");
    Window engine;
    if (!engine.open(kUart, 0x4000) || !engine.answers(Uart::FwRevision, value)) return false;
    bt.io.base = engine.base;
    return bt.found = true;
}

A14_RARE void powerOff()
{
    if (!bt.powered) return;
    qbt_set_service(bt.core, false);
    bt.serving = false;
    if (bt.uart->active() && !bt.uart->broken()) {
        bt.booting = true;      // for waitUntil: the chip's answer to the farewell
        (void)qbt_shutdown(bt.core);
        bt.booting = false;
    }
    (void)armcpu_spi_mask(kInterrupt, true);
    if (bt.mode != 2) {
        pin(kEnable, 3u << 6 | 1u << 9, 0);
        uartPins(false);
        IOSleep(100);
    }
    (void)bt.uart->reset();
    bt.powered = false;
}

A14_RARE int powerOn()
{
    if (bt.powered) return 0;
    if (!findHardware()) return -ENXIO;
    // The chip decides by the level of the wires what it does when it is enabled. So the UART takes the pins only after that.
    if (bt.mode != 2) {
        uartPins(false);
        pin(kEnable, 3u << 6 | 1u << 9, 0);
        IOSleep(100);
    }
    const bool ready = bt.uart->init() && bt.uart->rate(115200, a14::BtClock<Window>::kHz);
    IOLog("A14 bluetooth: UART ready=%u firmware=%08x disabled=%x fifo=%u/%u\n", unsigned(ready), bt.uart->firmware, bt.uart->disabled,
          bt.uart->txDepth, bt.uart->rxDepth);
    if (!ready) return -ENXIO;
    if (bt.mode == 2) bt.polling = true;
    else {
        if (!bt.attached) {
            const int error = armcpu_spi_attach(kInterrupt, false, fired, nullptr, nullptr, nullptr);
            IOLog("A14 bluetooth: interrupt line %d\n", error);
            bt.attached = !error;
            bt.polling = error != 0;
        }
        next("the chip's enable pin");
        pin(kEnable, 3u << 6 | 1u << 9, 1);
        IOSleep(60);
        uartPins(true);
        logPins("with the chip on");
    }
    bt.powered = true;
    if (!bt.uart->start()) return -EIO;
    if (bt.attached && !bt.polling) (void)armcpu_spi_mask(kInterrupt, false);
    bt.booting = true;
    const int error = qbt_boot(bt.core, kSpeed, bt.address);
    bt.booting = false;
    // The first answers came with the thread's own looks, too. No interrupt so far means that none will come.
    if (!error && bt.attached && !bt.uart->interrupts) bt.polling = true;
    struct qbt_info info;
    struct qbt_stats stats;
    qbt_get_info(bt.core, &info);
    qbt_get_stats(bt.core, &stats);
    IOLog("A14 bluetooth: start %d, chip product=%x soc=%x rom=%x patch=%x firmware \"%s\" baud=%u sent=%llu received=%llu commands=%llu timeouts=%llu\n",
          error, info.product, info.soc, info.rom, info.patch, info.firmware, info.baud, bt.uart->sent, bt.uart->received, stats.commands,
          stats.timeouts);
    IOLog("A14 bluetooth: uart events=%u line errors=%u pauses=%u last=%x/%x broken=%u polling=%u strays=%u\n", bt.uart->interrupts,
          bt.uart->lineErrors, bt.uart->pauses, bt.uart->lastTxIrq, bt.uart->lastRxIrq, unsigned(bt.uart->broken()), unsigned(bt.polling), bt.strays);
    return error;
}

// Any thread: an open of /dev/cu.BLTH, or the program that stands in for macOS's BlueTool.
int requestPower(void *, bool on)
{
    if (__atomic_load_n(&bt.ended, __ATOMIC_ACQUIRE)) return ENXIO;
    uint32_t none = 0;
    if (!__atomic_compare_exchange_n(&bt.request, &none, on ? 1u : 2u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
    wake(nullptr);
    return 0;
}

A14_RARE int turnOn()
{
    // macOS asks for a chip that does not start several times a second and for good. After three failures it gets a try a minute, then fewer.
    const bool often = bt.failures >= kMostFailures && nowNs(nullptr) < bt.nextTry;
    if (often) IOSleep(5000);
    int error = often ? -ENXIO : powerOn();
    if (error && error != -ENXIO && bt.mode != 2) {
        // Once more from the start, as Linux does.
        powerOff();
        error = powerOn();
    }
    if (error && !often) {
        ++bt.failures;
        const unsigned more = bt.failures > kMostFailures ? bt.failures - kMostFailures : 0;
        bt.nextTry = nowNs(nullptr) + (60000000000ull << (more < 6 ? more : 6));
        powerOff();
    } else if (!error) bt.failures = 0;
    struct qbt_info info;
    qbt_get_info(bt.core, &info);
    qbt_transport_power_result(true, error < 0 ? -error : error, info.firmware, info.baud);
    return error;
}

// bluetoothd's reading thread ends for good when the device stops answering, and Bluetooth would stay dead until the next restart of the
// laptop. A chip that reports a hardware error makes bluetoothd start itself again instead, and its open of the device starts the chip.
A14_RARE void tellMac()
{
    static constexpr uint8_t kHardwareError[] = {4, 0x10, 1, 0};
    if (bt.losses == kMostLosses) return;
    ++bt.losses;
    const uint32_t taken = qbt_transport_receive(kHardwareError, sizeof kHardwareError);
    IOLog("A14 bluetooth: the chip is lost, time %u, macOS told=%u\n", bt.losses, unsigned(taken == sizeof kHardwareError));
    IOSleep(500);       // what is unread goes away with the power
}

// ---- What macOS finds ----

// An address of the laptop's own, made from the board's id as Wi-Fi's is. macOS looks for it, and for the radio, in the device tree and among
// the devices.
A14_RARE bool publish()
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const char *c = "a14-bluetooth"; *c; ++c) hash = (hash ^ uint8_t(*c)) * 0x100000001b3ull;
    bool any = false;
    for (unsigned i = 0; id && i < id->getLength(); ++i) {
        const uint8_t byte = static_cast<const uint8_t *>(id->getBytesNoCopy())[i];
        any |= byte != 0;
        hash = (hash ^ byte) * 0x100000001b3ull;
    }
    for (unsigned i = 0; i < 6; ++i) bt.address[i] = uint8_t(hash >> (8 * i));
    bt.address[0] = uint8_t((bt.address[0] & 0xfe) | 2);
    if (any) chosen->setProperty("mac-address-bluetooth0", bt.address, sizeof bt.address);
    OSSafeReleaseNULL(chosen);
    IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    if (any && node) node->setProperty("local-mac-address", bt.address, sizeof bt.address);
    IOLog("A14 bluetooth: address=%u device tree entry=%u\n", unsigned(any), unsigned(node != nullptr));
    OSSafeReleaseNULL(node);
    IOService *platform = IOService::getPlatform();
    IOService *radio = any && platform ? new IOService : nullptr;
    if (!radio || !radio->init()) return false;
    uint32_t encoding = 1, speed = kSpeed;      // 1: H4
    radio->setName("bluetooth");
    radio->setProperty("device_type", "bluetooth");
    radio->setProperty("transport-encoding", &encoding, sizeof encoding);
    radio->setProperty("transport-speed", &speed, sizeof speed);
    radio->setProperty("local-mac-address", bt.address, sizeof bt.address);
    if (!radio->attach(platform)) { radio->release(); return false; }
    bt.radio = radio;
    radio->registerService();
    return true;
}

// ---- The thread ----

[[noreturn]] A14_RARE void giveUp(const char *why, int error)
{
    IOLog("A14 bluetooth: %s, Bluetooth stays off\n", why);
    __atomic_store_n(&bt.ended, 1u, __ATOMIC_RELEASE);
    qbt_transport_power_result(true, error, "", 0);
    thread_terminate(current_thread());
    __builtin_unreachable();
}

A14_RARE void report()
{
    struct qbt_stats s;
    qbt_get_stats(bt.core, &s);
    IOLog("A14 bluetooth: on=%u serving=%u sent=%llu received=%llu to-mac=%llu from-mac=%llu wakes=%llu/%llu retries=%llu malformed=%llu refused=%llu "
          "backpressure=%llu timeouts=%llu hardware=%llu/%llx\n", unsigned(bt.powered), unsigned(bt.serving), bt.uart->sent, bt.uart->received,
          s.delivered_bytes, s.host_bytes, s.wake_ind, s.wake_ack, s.wake_retries, s.malformed, s.tx_refused, s.backpressure, s.timeouts,
          s.hardware_errors, s.last_hardware_error);
    const struct qbt_discovery_stats &d = s.discovery;
    IOLog("A14 bluetooth: searches=%u/%u/%u found=%u/%u/%u events=%u line errors=%u pauses=%u polling=%u tty=%u/%u/%u/%u\n", d.sent[QBT_INQUIRY],
          d.sent[QBT_LE_SCAN_ENABLE], d.sent[QBT_LE_EXT_SCAN_ENABLE], d.inquiry_results, d.le_reports, d.le_extended_reports, bt.uart->interrupts,
          bt.uart->lineErrors, bt.uart->pauses, unsigned(bt.polling), qbt_transport_activity[0], qbt_transport_activity[1], qbt_transport_activity[2],
          qbt_transport_activity[3]);
}

void work()
{
    static uint8_t bytes[2048];
    uint64_t closeAt = 0, reportAt = nowNs(nullptr) + 20000000000ull;
    unsigned reports = 0;
    for (;;) {
        if (const uint32_t request = __atomic_exchange_n(&bt.request, 0u, __ATOMIC_ACQ_REL)) {
            if (request == 1) (void)turnOn();
            else {
                powerOff();
                qbt_transport_power_result(false, 0, "", 0);
            }
        }
        if (bt.powered) {
            pump(nullptr);
            const bool active = qbt_transport_active();
            if (active != bt.serving) {
                qbt_set_service(bt.core, active);
                bt.serving = active;
                bt.trace->reset();
                bt.pause->reset();
                // LE scans take a fifth of the time at most, also when no link is new.
                if (active) qbt_set_wifi_coex(bt.core, true);
                closeAt = active ? 0 : nowNs(nullptr) + 500000000;
            }
            if (bt.serving) bt.pause->step(nowNs(nullptr));
            size_t room = qbt_transmit_capacity(bt.core);
            room = room > Pause::kRoom && !bt.pause->busy() ? room - Pause::kRoom : 0;
            if (room > sizeof bytes) room = sizeof bytes;
            const uint32_t count = room ? qbt_transport_tx_take(bytes, uint32_t(room)) : 0;
            if (count) bt.pause->fromMac(bytes, count, nowNs(nullptr));
            qbt_step(bt.core);
            struct qbt_info info;
            qbt_get_info(bt.core, &info);
            // bluetoothd starts the chip again by opening the device.
            if (info.state == 3 || bt.uart->broken() || (closeAt && nowNs(nullptr) >= closeAt)) {
                const int error = info.state == 3 ? info.error : bt.uart->broken() ? -EIO : 0;
                IOLog("A14 bluetooth: off, error %d, uart last=%x/%x\n", error, bt.uart->lastTxIrq, bt.uart->lastRxIrq);
                if (error && active) tellMac();
                powerOff();
                qbt_transport_power_result(false, error < 0 ? -error : error, info.firmware, info.baud);
                closeAt = 0;
            }
        }
        const uint64_t now = nowNs(nullptr);
        if (now >= reportAt) {
            report();
            reportAt = now + (++reports < 8 ? 20000000000ull : 120000000000ull);
        }
        uint64_t until = bt.powered ? qbt_deadline(bt.core) : UINT64_MAX;
        if (closeAt && closeAt < until) until = closeAt;
        if (bt.powered && bt.serving && bt.pause->deadline() < until) until = bt.pause->deadline();
        // Bytes that macOS has not taken yet: qbt_tty.c wakes this thread when it does.
        waitUntil(nullptr, until < reportAt ? until : reportAt);
    }
}

A14_RARE void begin(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "a14-bluetooth");
    bt.io.guard = IOSimpleLockAlloc();
    void *memory = IOMallocZeroData(sizeof(Uart)), *second = IOMallocZeroData(sizeof(Trace)), *third = IOMallocZeroData(sizeof(Pause));
    struct qbt_platform board = {};
    board.allocate = allocate;
    board.release = release;
    board.now_ns = nowNs;
    board.uart_write = writeUart;
    board.uart_drained = drained;
    board.uart_speed = setRate;
    board.uart_flow = setFlow;
    board.clock = clockVote;
    board.pump = pump;
    board.wait_until = waitUntil;
    board.receive = toMac;
    board.firmware_get = firmwareGet;
    board.firmware_put = firmwarePut;
    board.log = say;
    bt.core = qbt_create(&board);
    const struct qbt_transport_ops transport = {nullptr, wake, requestPower};
    // From here on an open of the device waits for the first start's result.
    if (const int error = qbt_transport_init(&transport)) IOLog("A14 bluetooth: serial device %d\n", error);
    if (!bt.io.guard || !memory || !second || !third || !bt.core) giveUp("no memory", ENOMEM);
    bt.uart = new (memory) Uart(bt.io);
    bt.trace = new (second) Trace(Say{});
    bt.pause = new (third) Pause(Between{});
    const bool shown = publish();

    if (bt.mode == 2) {
        IOSleep(3000);
        const int error = turnOn();
        IOLog("A14 bluetooth: self-test ended, start %d, shown=%u\n", error, unsigned(shown));
        giveUp("no chip here", ENXIO);
    }
    if (!shown) giveUp("macOS cannot see the radio", ENXIO);
    unsigned waited = 0;
    for (; waited < 1200 && !__atomic_load_n(&a14_wifi_settled, __ATOMIC_ACQUIRE); ++waited) IOSleep(250);
    uint8_t *file = nullptr;
    size_t size = 0;
    int error = EAGAIN;
    for (unsigned i = 0; i < 1200 && error == EAGAIN; ++i) {
        if (i) IOSleep(250);
        error = a14_bt_firmware_read("qca/hpbtfw21.tlv", &file, &size);
    }
    if (!error) IOFreeData(file, size);
    IOLog("A14 bluetooth: Wi-Fi state=%u after %u ms, firmware files: error %d\n", a14_wifi_settled, waited * 250, error);
    if (error) giveUp("no firmware files", ENXIO);
    int mark = -1;
    for (unsigned i = 0; i < 150 && mark < 0; ++i) {
        if (i) IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    const bool go = a14_drive_mark(kMarkAt, tries < 2 ? kTry << 2 | (tries + 1) : 0) >= 0 && tries < 2;
    IOLog("A14 bluetooth: mark=%d go=%u\n", mark, unsigned(go));
    if (!go) giveUp("two starts did not survive it", ENXIO);
    (void)turnOn();
    thread_t cleaner = nullptr;
    if (kernel_thread_start([](void *, wait_result_t) {
            IOSleep(30000);
            IOLog("A14 bluetooth: mark cleared=%d\n", a14_drive_mark(kMarkAt, 0));
            thread_terminate(current_thread());
        }, nullptr, &cleaner) == KERN_SUCCESS) thread_deallocate(cleaner);
    work();
}

}  // namespace

extern "C" A14_RARE void a14_bluetooth_probe(void)
{
    bt.mode = 1;
    PE_parse_boot_argn("a14-bluetooth", &bt.mode, sizeof bt.mode);
    if (!bt.mode) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(begin, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
