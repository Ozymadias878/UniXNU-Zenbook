// SPDX-License-Identifier: GPL-2.0-only
// The laptop's internal drive as a disk that macOS can read and nothing can change. NvmeReadOnly.h holds the only commands there are, the
// read among them; A14NvmeLink.h switches the drive's PCIe link on. This file supplies memory and interrupts and answers macOS.
// Data goes through this driver's own memory, so the drive never gets an address of anyone else's.
// macOS neither mounts the volumes by itself nor offers to initialise the disk ("autodiskmount", see publish()).
// It starts late, on its own thread, and every failure ends with a line in the log and no disk. A byte on the USB drive counts starts that
// did not survive this: after two, the next start leaves the drive alone and the one after it tries again.
// With bit 1 of kern.a14_rest (A14Sleep.cpp) the drive and its link go off after 30 s without a read, asleep or awake, and the next read
// brings them back, which takes about half a second. Nothing is sent to the drive for that but the notice of a normal shutdown.
// Boot argument a14-nvme: 0 off, 2 the emulator's drive and the test in A14NvmeTest.h.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOMedia.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include "../yoga-usb/A14Rpmh.h"
#include "A14NvmeLink.h"
#include "NvmeReadOnly.h"

extern "C" {
void a14_nvme_static_init(void) __asm__("__GLOBAL__sub_I_A14Nvme.cpp");
bool a14_storage_class(void (*init)(void));     // SourceStorage.cpp, scripts/build-yoga-usb-storage.py
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
extern volatile uint32_t a14_rest_ways;         // A14Sleep.cpp
void a14_nvme_probe(void);
void a14_nvme_farewell(void);
}

// The kernel's __TEXT is nearly full, and little of this runs often.
#define A14_RARE __attribute__((noinline, cold, minsize))

class A14NvmeDisk final : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(A14NvmeDisk)
public:
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override { return kIOReturnSuccess; }     // nothing was ever written
    IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override { return kIOReturnUnsupported; }
    char *getVendorString() override { return const_cast<char *>(""); }
    char *getProductString() override;
    char *getRevisionString() override { return const_cast<char *>(""); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("read-only"); }
    IOReturn reportBlockSize(UInt64 *value) override;
    IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *value) override;
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(A14NvmeDisk, IOBlockStorageDevice)

namespace {

struct Window {
    IOMemoryMap *map;
    volatile uint32_t *base;
    uint32_t start, bytes;
    A14_RARE bool open(uint64_t address, uint32_t length) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, length);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        start = uint32_t(address);
        bytes = length;
        return base != nullptr;
    }
    // An access that faults gives all ones, which the callers take for a drive that is gone.
    bool answers(uint32_t reg, uint32_t &value) const { return reg < bytes && yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr); }
    uint32_t read(uint32_t reg) const { uint32_t value = ~0u; return answers(reg, value) ? value : ~0u; }
    void write(uint32_t reg, uint32_t value) const { if (reg < bytes) (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr); }
};

// Physical addresses, for A14NvmeLink.h.
struct Hardware {
    Window windows[10];
    unsigned count;
    A14_RARE bool add(uint32_t address, uint32_t bytes) { return count < 10 && windows[count].open(address, bytes) && ++count; }
    const Window *find(uint32_t address) const {
        for (unsigned i = 0; i < count; ++i) if (address - windows[i].start < windows[i].bytes) return windows + i;
        return nullptr;
    }
    A14_RARE bool answers(uint32_t address, uint32_t &value) const { const Window *w = find(address); return w && w->answers(address - w->start, value); }
    A14_RARE uint32_t read(uint32_t address) const { const Window *w = find(address); return w ? w->read(address - w->start) : ~0u; }
    A14_RARE void write(uint32_t address, uint32_t value) const { if (const Window *w = find(address)) w->write(address - w->start, value); }
    void sleep(unsigned ms) const { IOSleep(ms); }
    void delay(unsigned us) const { IODelay(us); }
    // The log gets time to reach the USB drive, so that a step that hangs the machine is its last line.
    bool quiet;
    A14_RARE void say(const char *what) const { if (!quiet) { IOLog("A14 NVMe: next: %s\n", what); IOSleep(300); } }
};
using Link = a14::NvmeLink<Hardware>;

struct Registers {
    Window *window;
    uint32_t read(uint32_t reg) const { return window->read(reg); }
    void write(uint32_t reg, uint32_t value) const { window->write(reg, value); }
    void sleep(unsigned ms) const { IOSleep(ms); }
    void barrier() const { __asm__ volatile("dsb sy" ::: "memory"); }
};
using Nvme = a14::NvmeReadOnly<Registers>;

struct Request {
    Request *next;
    IOMemoryDescriptor *buffer;
    IOStorageCompletion completion;
    uint64_t block, bytes, sent;        // bytes and sent count from the start of the request
    uint32_t flying;                    // slots that work for it
    IOReturn result;
    bool listed;                        // in the list below, where pump() ends it
};
struct Slot {
    Request *request;                   // none: free
    uint8_t *memory;
    uint64_t at, began;                 // at: offset in the request
    uint32_t bytes, tries;
};

constexpr uint32_t kMarkAt = 26;        // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 9;                 // the mark is kTry << 2 | starts that did not come back
constexpr unsigned kPatienceMs = 15000, kRepairs = 3;

struct Drive {
    IOLock *lock;                       // of the queues and everything below
    Hardware hardware;
    Window registers;
    Registers bus;
    Link *link;                         // none in the emulator
    Nvme *nvme;
    A14NvmeDisk *disk;
    IOBufferMemoryDescriptor *memory;
    Slot slots[Nvme::kSlots];
    Request *first, *last;              // with bytes that are not sent yet
    uint32_t busy, line;
    bool online, polling, fake;
    bool resting;                       // drive and link are off; requests wait in the list
    uint64_t used;                      // nowMs() of the last work
    uint32_t rests, rises;
    a14::NvmeDisk shown;                // what macOS is told, also while the driver asks the drive anew
    volatile uint32_t awake, interrupts, strange;
    uint64_t reads, readBytes, failures;
    unsigned repairs;
} drive;

uint64_t nowMs() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000; }

// ---- interrupts ----
void wake() { __atomic_store_n(&drive.awake, 1u, __ATOMIC_RELEASE); thread_wakeup(event_t(&drive.awake)); }
void fired(void *)
{
    drive.interrupts = drive.interrupts + 1;
    if (drive.fake) {
        // The emulator's line stays up until the answers are taken: worker() opens it again.
        armcpu_spi_mask(drive.line, true);
    } else {
        const uint32_t status = drive.hardware.read(a14::kNvmeMsiStatus);
        if (status) drive.hardware.write(a14::kNvmeMsiStatus, status);
        // A line with nothing to clear would never stop. Without it the worker looks by itself.
        drive.strange = status && status != ~0u ? 0 : drive.strange + 1;
        if (drive.strange > 10000) { armcpu_spi_mask(drive.line, true); drive.polling = true; }
    }
    wake();
}
// True when woken, false when the time was up.
bool wait(unsigned ms)
{
    if (__atomic_exchange_n(&drive.awake, 0u, __ATOMIC_ACQ_REL)) return true;
    assert_wait_timeout(event_t(&drive.awake), THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&drive.awake, 0u, __ATOMIC_ACQ_REL)) { clear_wait(current_thread(), THREAD_AWAKENED); return true; }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&drive.awake, 0u, __ATOMIC_ACQ_REL);
}

// ---- requests; `lock` is held unless it says otherwise ----
bool launch(uint32_t index)
{
    Slot &slot = drive.slots[index];
    const uint32_t size = drive.nvme->disk.blockBytes;
    slot.began = nowMs();
    return drive.nvme->read(index, slot.request->block + slot.at / size, slot.bytes / size);
}
void unlinkFirst()
{
    drive.first->listed = false;
    drive.first = drive.first->next;
    if (!drive.first) drive.last = nullptr;
}
// Gives free slots to waiting requests. Requests that ended without any slot come back in a list, to be answered without the lock.
Request *pump()
{
    Request *ended = nullptr;
    if (drive.resting) return ended;
    while (Request *r = drive.first) {
        if (r->result == kIOReturnSuccess && !drive.online) r->result = kIOReturnNotResponding;
        if (r->result != kIOReturnSuccess || r->sent == r->bytes) {
            unlinkFirst();
            if (!r->flying) { r->next = ended; ended = r; }
            continue;
        }
        uint32_t index = 0;
        while (index < Nvme::kSlots && drive.slots[index].request) ++index;
        if (index == Nvme::kSlots) break;
        Slot &slot = drive.slots[index];
        const uint64_t left = r->bytes - r->sent;
        slot.request = r;
        slot.at = r->sent;
        slot.bytes = left < drive.nvme->disk.transferBytes ? uint32_t(left) : drive.nvme->disk.transferBytes;
        slot.tries = 0;
        if (!launch(index)) {
            slot.request = nullptr;
            r->result = kIOReturnIOError;
            continue;
        }
        r->sent += slot.bytes;
        ++r->flying;
        ++drive.busy;
    }
    return ended;
}
// Frees the slot. True when that was the last one of a request that is out of the list: the caller answers it.
bool land(uint32_t index, IOReturn result)
{
    Request *r = drive.slots[index].request;
    drive.slots[index].request = nullptr;
    --drive.busy;
    if (result != kIOReturnSuccess && r->result == kIOReturnSuccess) r->result = result;
    return !--r->flying && !r->listed;
}
// Without the lock.
void answer(Request *r)
{
    const IOReturn result = r->result;
    IOStorageCompletion completion = r->completion;
    const uint64_t bytes = result == kIOReturnSuccess ? r->bytes : 0;
    r->buffer->release();
    IOFreeType(r, Request);
    completion.action(completion.target, completion.parameter, result, bytes);
}
void answerAll(Request *list)
{
    while (Request *r = list) { list = r->next; answer(r); }
}

// The controller stopped answering, or says that it failed: off, on, and the reads it had once more.
A14_RARE void repair()
{
    Nvme &nvme = *drive.nvme;
    const uint64_t blocks = nvme.disk.blocks;
    const uint32_t size = nvme.disk.blockBytes;
    IOLog("A14 NVMe: no answer, status=%x busy=%u interrupts=%u\n", drive.bus.read(a14::kNvmeStatus), drive.busy, drive.interrupts);
    const bool stopped = nvme.off();
    // A drive that does not stop is cut off from the memory instead.
    if (!stopped && drive.link) drive.link->disable();
    const a14::NvmeStep step = !stopped ? a14::kNvmeStaysOn : ++drive.repairs > kRepairs ? a14::kNvmeGone : nvme.start();
    drive.online = step == a14::kNvmeReady && nvme.disk.blocks == blocks && nvme.disk.blockBytes == size;
    IOLog("A14 NVMe: start again %u: step=%d online=%u\n", drive.repairs, step, unsigned(drive.online));
    Request *ended = nullptr;
    for (uint32_t i = 0; i < Nvme::kSlots; ++i) {
        if (!drive.slots[i].request) continue;
        nvme.forget(i);
        if (drive.online && launch(i)) continue;
        Request *r = drive.slots[i].request;
        if (land(i, kIOReturnNotResponding)) { r->next = ended; ended = r; }
    }
    Request *more = pump();
    IOLockUnlock(drive.lock);
    answerAll(ended);
    answerAll(more);
    IOLockLock(drive.lock);
}

// ---- the drive and its link off while nobody reads; both by the worker ----
constexpr uint32_t kRestMarkAt = 38;    // 1 during these steps, so that one that hangs is not tried again (A14Sleep.cpp)
bool mayRest() { return drive.fake || a14_rest_ways & 1; }

A14_RARE void rest()
{
    IOLockLock(drive.lock);
    drive.resting = drive.online && !drive.busy && !drive.first;
    IOLockUnlock(drive.lock);
    if (!drive.resting) return;
    if (!drive.fake && a14_drive_mark(kRestMarkAt, 1) != 1) {       // without the mark the drive stays on
        IOLockLock(drive.lock);
        drive.resting = false;
        drive.used = nowMs();
        Request *ended = pump();
        IOLockUnlock(drive.lock);
        return answerAll(ended);
    }
    const bool ready = drive.nvme->farewell(), stopped = drive.nvme->off();
    if (!drive.fake) {
        // Its registers are gone in a moment, so nothing may look at them for an interrupt.
        if (drive.line) armcpu_spi_mask(drive.line, true);
        IOSleep(2);
        drive.link->disable();
        drive.link->stop();
        (void)a14_drive_mark(kRestMarkAt, 0);
    }
    if (++drive.rests <= 3 || !ready || !stopped)
        IOLog("A14 NVMe: off while nobody reads, times=%u ready=%u stopped=%u\n", drive.rests, unsigned(ready), unsigned(stopped));
}
A14_RARE bool rise()
{
    Nvme &nvme = *drive.nvme;
    if (drive.fake) return nvme.start() == a14::kNvmeReady;
    Link &link = *drive.link;
    const uint32_t bar = link.bar;
    for (unsigned round = 0; round < 3; ++round) {
        drive.hardware.quiet = !round;
        a14::NvmeLinkStep step = link.start(round < 2 ? 3 : 1);
        if (step == a14::kLinkReady) step = link.open();
        if (step == a14::kLinkReady && link.bar == bar && nvme.off()) {
            const bool signals = link.interrupts(drive.memory->getPhysicalSegment(4096 * Nvme::kIdentifyPage, nullptr, kIOMemoryMapperNone) + 4092);
            if (signals && drive.line && !drive.polling) armcpu_spi_mask(drive.line, false);
            else drive.polling = true;
            link.enable();
            if (nvme.start() == a14::kNvmeReady) return true;
            (void)nvme.off();
            if (drive.line) armcpu_spi_mask(drive.line, true);
            IOSleep(2);
            link.disable();
        }
        IOLog("A14 NVMe: not back, link step=%d bar=%x\n", step, link.bar);
    }
    return false;
}
A14_RARE void back()
{
    const uint64_t began = nowMs();
    if (!drive.fake) (void)a14_drive_mark(kRestMarkAt, 1);
    const bool good = rise() && drive.nvme->disk.blocks == drive.shown.blocks && drive.nvme->disk.blockBytes == drive.shown.blockBytes;
    if (!drive.fake) (void)a14_drive_mark(kRestMarkAt, 0);
    if (++drive.rises <= 3 || !good) IOLog("A14 NVMe: back=%u after %llu ms, times=%u\n", unsigned(good), nowMs() - began, drive.rises);
    IOLockLock(drive.lock);
    drive.online = good;
    drive.resting = false;
    drive.used = nowMs();
    Request *ended = pump();
    IOLockUnlock(drive.lock);
    answerAll(ended);
}

void worker()
{
    bool late = false;
    for (;;) {
        const bool woken = wait(!drive.busy ? 10000 : drive.polling ? 1 : 1000);
        if (drive.resting) {
            // Whoever adds to the list wakes this thread afterwards.
            if (__atomic_load_n(&drive.first, __ATOMIC_ACQUIRE) || !mayRest()) back();
            continue;
        }
        struct { uint32_t slot, status; } came[Nvme::kSlots];
        uint32_t count = 0;
        IOLockLock(drive.lock);
        if (drive.online) drive.nvme->reap([&](uint32_t slot, uint32_t status) { came[count++] = {slot, status}; });
        // Answers without an interrupt, twice in a row: interrupts do not work here.
        if (count && !woken && !drive.polling) {
            if (late) { drive.polling = true; IOLog("A14 NVMe: no interrupts, looking by itself\n"); }
            late = true;
        } else if (count) late = false;
        IOLockUnlock(drive.lock);
        if (drive.fake) armcpu_spi_mask(drive.line, false);

        for (uint32_t i = 0; i < count; ++i) {
            Slot &slot = drive.slots[came[i].slot];
            Request *r = slot.request;
            IOReturn result = kIOReturnSuccess;
            if (came[i].status) {
                // Bit 14 says that trying again is of no use.
                const bool again = !(came[i].status & 1u << 14) && ++slot.tries < 4;
                IOLockLock(drive.lock);
                const bool sent = again && drive.online && launch(came[i].slot);
                ++drive.failures;
                IOLockUnlock(drive.lock);
                if (drive.failures < 50) IOLog("A14 NVMe: read failed, status=%x bytes=%u again=%u\n", came[i].status, slot.bytes, unsigned(sent));
                if (sent) continue;
                result = kIOReturnIOError;
            } else if (r->buffer->writeBytes(slot.at, slot.memory, slot.bytes) != slot.bytes) {
                result = kIOReturnVMError;
            }
            IOLockLock(drive.lock);
            ++drive.reads;
            drive.readBytes += slot.bytes;
            const bool done = land(came[i].slot, result);
            Request *ended = pump();
            IOLockUnlock(drive.lock);
            if (done) answer(r);
            answerAll(ended);
        }

        IOLockLock(drive.lock);
        const uint64_t now = nowMs();
        if (count || drive.busy) drive.used = now;
        bool stuck = false;
        for (const Slot &slot : drive.slots) if (slot.request && now - slot.began > kPatienceMs) stuck = true;
        if (drive.online && drive.busy && (stuck || (!count && !woken && !drive.nvme->alive()))) repair();
        IOLockUnlock(drive.lock);
        if (mayRest() && drive.online && !drive.busy && now - drive.used >= (drive.fake ? 15000 : 30000)) rest();
    }
}

// ---- start ----
// All of the driver's memory: the queues and lists, and 128 KB for each of 16 reads at a time. No two pages have to be next to each other.
A14_RARE bool takeMemory(bool low)
{
    constexpr uint32_t bytes = (Nvme::kPages + Nvme::kSlots * Nvme::kSlotPages) * 4096;
    auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone),
                                                                    bytes, low ? 0xfffff000ull : 0xffffff000ull);
    if (!memory || memory->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(memory); return false; }
    auto *at = static_cast<uint8_t *>(memory->getBytesNoCopy());
    uint64_t lowest = ~0ull, highest = 0;
    bool good = !(uintptr_t(at) & 4095);
    for (uint32_t i = 0; good && i < bytes / 4096; ++i) {
        IOByteCount length = 0;
        const uint64_t address = memory->getPhysicalSegment(4096ull * i, &length, kIOMemoryMapperNone);
        good = address && !(address & 4095) && length >= 4096;
        if (address < lowest) lowest = address;
        if (address > highest) highest = address;
        const uint32_t part = i - Nvme::kPages;
        if (i < Nvme::kPages) drive.nvme->page(i, {at + 4096ull * i, address});
        else drive.nvme->slotPage(part / Nvme::kSlotPages, part % Nvme::kSlotPages, address);
    }
    for (uint32_t i = 0; i < Nvme::kSlots; ++i) drive.slots[i].memory = at + (Nvme::kPages + i * Nvme::kSlotPages) * 4096;
    IOLog("A14 NVMe: memory=%u from %llx to %llx\n", unsigned(good), lowest, highest);
    if (!good) { memory->complete(); memory->release(); return false; }
    drive.memory = memory;
    return true;
}
// Only once the controller is off.
A14_RARE void giveMemory()
{
    if (drive.memory) { drive.memory->complete(); drive.memory->release(); }
    drive.memory = nullptr;
}

A14_RARE bool startController()
{
    const a14::NvmeStep step = drive.nvme->start();
    const a14::NvmeDisk &d = drive.nvme->disk;
    IOLog("A14 NVMe: controller step=%d refusal=%x version=%x status=%x\n", step, drive.nvme->lastRefusal(), d.version, drive.bus.read(a14::kNvmeStatus));
    if (step != a14::kNvmeReady) return false;
    IOLog("A14 NVMe: %s, %llu blocks of %u bytes, %u KB at a time, locked=%u\n", d.model, d.blocks, d.blockBytes, d.transferBytes >> 10, unsigned(d.locked));
    return true;
}

A14_RARE bool tryLaptop(unsigned round)
{
    Link &link = *drive.link;
    Hardware &h = drive.hardware;
    const bool kept = !round && link.runs();
    IOLog("A14 NVMe: try %u, running since the firmware=%u, power and clocks", round + 1, unsigned(kept));
    for (unsigned i = 0; i < 8; ++i) IOLog(" %x", link.report(i));
    IOLog("\n");
    a14::NvmeLinkStep step = kept ? a14::kLinkReady : link.start(round < 2 ? 3 : 1);
    // Each block only if the start got as far as giving it power and clocks.
    IOLog("A14 NVMe: link step=%d stopped clock=%x", step, link.stopped);
    if (step == a14::kLinkNoSettings || step == a14::kLinkPhySilent)
        IOLog(" phy=%x %x %x", h.read(a14::kNvmePhy + 0x1244), h.read(a14::kNvmePhy + 0x1240), h.read(a14::kNvmePhy + 0x1214));
    if (step == a14::kLinkReady || step == a14::kLinkDown) IOLog(" state=%x speed=%u lanes=%u", link.state(), link.speed(), link.lanes());
    IOLog("\n");
    if (step == a14::kLinkReady) step = link.open();
    IOLog("A14 NVMe: drive step=%d id=%x bar=%x bytes=%x\n", step, link.drive, link.bar, link.barBytes);
    if (step != a14::kLinkReady) return false;
    if (!drive.registers.base && (!h.add(link.bar, link.barBytes < 0x10000 ? link.barBytes : 0x10000))) return false;
    drive.registers = *h.find(link.bar);
    // Off before it may reach memory: a firmware that left it running left it addresses of its own.
    if (!drive.nvme->off() || !takeMemory(round > 0)) { IOLog("A14 NVMe: not ready to start\n"); return false; }
    // The page is only an address: the PCIe controller takes the write for itself.
    const bool signals = link.interrupts(drive.memory->getPhysicalSegment(4096 * Nvme::kIdentifyPage, nullptr, kIOMemoryMapperNone) + 4092);
    if (signals && !drive.line) {
        const int attached = armcpu_spi_attach(32 + a14::kNvmeMsiLine, false, fired, nullptr, nullptr, nullptr);
        if (!attached) drive.line = 32 + a14::kNvmeMsiLine;
        IOLog("A14 NVMe: interrupts=%d\n", attached);
    }
    drive.polling = !signals || !drive.line;
    link.enable();
    if (startController()) return true;
    const bool off = drive.nvme->off();
    link.disable();
    IOSleep(100);
    if (off) giveMemory();
    return false;
}

A14_RARE bool startLaptop()
{
    Hardware &h = drive.hardware;
    A14Rpmh<Window> power("A14 NVMe");
    if (!power.open() || !h.add(a14::kNvmeGcc, 0xb0000) || !h.add(a14::kNvmeTcsr, 0x1000) || !h.add(a14::kNvmeTlmm + 0x1000 * 18, 0x1000) ||
        !h.add(a14::kNvmeTlmm + 0x1000 * 152, 0x3000) || !h.add(a14::kNvmeParf, 0x3000) || !h.add(a14::kNvmePhy, 0x2000) ||
        !h.add(a14::kNvmeRoot, 0x1000) || !h.add(a14::kNvmeAtu, 0x1000) || !h.add(a14::kNvmeConfig, 0x1000)) return false;
    drive.link = IOMallocType(Link);
    new (drive.link) Link(h);
    power.rail("ldod1", 880);
    power.rail("ldoj2", 1256);
    power.bus("PC0", 4000000);
    for (unsigned round = 0; round < 3; ++round) {
        if (round == 2) power.level("cx.lvl");
        if (tryLaptop(round)) return true;
        IOSleep(500);
    }
    return false;
}

// QEMU's `-device nvme` on its PCI bus, which the firmware has set up.
A14_RARE bool startEmulator()
{
    Window config = {};
    if (!config.open(0x3f000000, 0x100000)) return false;
    for (uint32_t slot = 0; slot < 32; ++slot) {
        const uint32_t at = slot << 15;
        if (config.read(at + 8) >> 8 != 0x010802) continue;
        config.write(at + 4, 6);
        const uint64_t base = (config.read(at + 0x10) & ~15u) | uint64_t(config.read(at + 0x14)) << 32;
        drive.line = 32 + 3 + ((slot + (config.read(at + 0x3c) >> 8 & 0xff) - 1) & 3);
        if (!drive.registers.open(base, 0x2000) || !drive.nvme->off() || !takeMemory(false)) return false;
        IOLog("A14 NVMe: emulator slot=%u base=%llx interrupts=%d\n", slot, base, armcpu_spi_attach(drive.line, false, fired, nullptr, nullptr, nullptr));
        return startController();
    }
    return false;
}

A14_RARE void describe(OSDictionary *d, const char *key, const char *value)
{
    OSString *text = OSString::withCString(value);
    if (d && text) d->setObject(key, text);
    OSSafeReleaseNULL(text);
}

A14_RARE bool publish()
{
    if (!a14_storage_class(a14_nvme_static_init)) return false;
    drive.shown = drive.nvme->disk;
    drive.used = nowMs();
    A14NvmeDisk *disk = OSTypeAlloc(A14NvmeDisk);
    IOService *parent = IOService::getPlatform() ? IOService::getPlatform()->getProvider() : nullptr;
    if (!disk || !parent || !disk->init(static_cast<OSDictionary *>(nullptr))) return false;
    OSDictionary *device = OSDictionary::withCapacity(2), *protocol = OSDictionary::withCapacity(2);
    describe(device, kIOPropertyMediumTypeKey, kIOPropertyMediumTypeSolidStateKey);
    describe(device, kIOPropertyProductNameKey, drive.nvme->disk.model);
    describe(protocol, kIOPropertyPhysicalInterconnectTypeKey, kIOPropertyPhysicalInterconnectTypePCIExpress);
    describe(protocol, kIOPropertyPhysicalInterconnectLocationKey, kIOPropertyInternalKey);
    if (device) disk->setProperty(kIOPropertyDeviceCharacteristicsKey, device);
    if (protocol) disk->setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
    OSSafeReleaseNULL(device);
    OSSafeReleaseNULL(protocol);
    // DiskArbitration looks for this from each partition upwards (DADisk.c). False means that nothing is mounted unless someone asks for it,
    // and that the disk is never called unreadable (_DAUnitIsUnreadable), which is when macOS offers to initialise one.
    disk->setProperty("autodiskmount", kOSBooleanFalse);
    if (!disk->attach(parent)) return false;
    if (!disk->start(parent)) { disk->detach(parent); return false; }
    drive.disk = disk;
    disk->registerService();
    return true;
}

// What a volume says it is in its first sector. Nothing else of the sector is kept or logged.
struct Look { IOBufferMemoryDescriptor *buffer; volatile uint32_t done; IOReturn result; };
A14_RARE const char *holds(uint64_t from)
{
    Look *look = IOMallocType(Look);
    *look = {};
    look->buffer = IOBufferMemoryDescriptor::withCapacity(4096, kIODirectionIn);
    if (!look->buffer) { IOFreeType(look, Look); return "?"; }
    IOStorageCompletion completion = {};
    completion.target = look;
    completion.action = [](void *target, void *, IOReturn status, UInt64) {
        static_cast<Look *>(target)->result = status;
        __atomic_store_n(&static_cast<Look *>(target)->done, 1u, __ATOMIC_RELEASE);
    };
    const uint32_t size = drive.shown.blockBytes;
    if (drive.disk->doAsyncReadWrite(look->buffer, from / size, 4096 / size, nullptr, &completion) != kIOReturnSuccess) {
        look->result = kIOReturnError;
        look->done = 1;
    }
    for (unsigned i = 0; i < 2000 && !__atomic_load_n(&look->done, __ATOMIC_ACQUIRE); ++i) IOSleep(10);
    if (!look->done) return "no answer";        // the read still has the memory, so it stays
    const auto *bytes = static_cast<const char *>(look->buffer->getBytesNoCopy());
    const char *what = look->result != kIOReturnSuccess ? "read error" : !memcmp(bytes + 3, "-FVE-FS-", 8) ? "BitLocker" :
                       !memcmp(bytes + 3, "NTFS    ", 8) ? "NTFS" : !memcmp(bytes + 3, "EXFAT   ", 8) ? "exFAT" :
                       !memcmp(bytes + 82, "FAT32   ", 8) || !memcmp(bytes + 54, "FAT", 3) ? "FAT" : "something else";
    look->buffer->release();
    IOFreeType(look, Look);
    return what;
}

// The disk and its partitions the way macOS has them, by the names that diskutil uses. Answers how many there are, or 0 if one takes writes.
A14_RARE uint32_t tellMedia(IOMedia **whole)
{
    uint32_t count = 0;
    bool writable = false;
    OSIterator *all = IORegistryIterator::iterateOver(drive.disk, gIOServicePlane, kIORegistryIterateRecursively);
    while (OSObject *entry = all ? all->getNextObject() : nullptr) {
        if (!entry->metaCast("IOMedia")) continue;
        auto *media = static_cast<IOMedia *>(entry);
        OSString *name = OSDynamicCast(OSString, media->getProperty("BSD Name")), *content = OSDynamicCast(OSString, media->getProperty("Content"));
        writable |= media->isWritable();
        IOLog("A14 NVMe: %s, %llu MB, type=%s holds=%s writable=%u\n", name ? name->getCStringNoCopy() : "no name", media->getSize() >> 20,
              content ? content->getCStringNoCopy() : "-", count ? holds(media->getBase()) : "partitions", unsigned(media->isWritable()));
        if (!count++ && whole) *whole = media;
    }
    OSSafeReleaseNULL(all);
    return writable ? 0 : count;
}

#include "A14NvmeTest.h"

A14_RARE void begin(void *mode, wait_result_t)
{
    thread_set_thread_name(current_thread(), "a14-nvme");
    drive.fake = reinterpret_cast<uintptr_t>(mode) == 2;
    // After the desktop's own start.
    IOSleep(drive.fake ? 3000 : 45000);
    int mark = drive.fake ? 0 : -1;
    for (unsigned i = 0; i < 150 && mark < 0; ++i) {
        if (i) IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    bool go = mark >= 0 && tries < 2;
    if (!drive.fake && mark >= 0) go = a14_drive_mark(kMarkAt, go ? kTry << 2 | (tries + 1) : 0) >= 0 && go;
    IOLog("A14 NVMe: mark=%d go=%u, read-only\n", mark, unsigned(go));
    drive.lock = IOLockAlloc();
    drive.nvme = static_cast<Nvme *>(IOMallocZeroData(sizeof(Nvme)));
    if (!go || !drive.lock || !drive.nvme) thread_terminate(current_thread());
    drive.bus.window = &drive.registers;
    new (drive.nvme) Nvme(drive.bus);
    drive.online = drive.fake ? startEmulator() : startLaptop();
    const bool shown = drive.online && publish();
    IOLog("A14 NVMe: ready=%u disk=%u polling=%u\n", unsigned(drive.online), unsigned(shown), unsigned(drive.polling));
    if (!drive.fake) {
        thread_t cleaner = nullptr;
        // macOS reads the partitions first: only a start that survives that counts.
        if (kernel_thread_start([](void *, wait_result_t) {
                IOSleep(drive.online ? 30000 : 1000);
                IOLog("A14 NVMe: mark cleared=%d, reads=%llu MB=%llu failures=%llu interrupts=%u polling=%u\n", a14_drive_mark(kMarkAt, 0), drive.reads,
                      drive.readBytes >> 20, drive.failures, drive.interrupts, unsigned(drive.polling));
                if (drive.disk) (void)tellMedia(nullptr);
                thread_terminate(current_thread());
            }, nullptr, &cleaner) == KERN_SUCCESS) thread_deallocate(cleaner);
    } else if (shown) {
        thread_t test = nullptr;
        if (kernel_thread_start(nvmeTest, nullptr, &test) == KERN_SUCCESS) thread_deallocate(test);
    }
    if (!shown) thread_terminate(current_thread());
    worker();
}

}  // namespace

char *A14NvmeDisk::getProductString() { return drive.shown.model; }
IOReturn A14NvmeDisk::reportBlockSize(UInt64 *value) { *value = drive.shown.blockBytes; return kIOReturnSuccess; }
IOReturn A14NvmeDisk::reportMaxValidBlock(UInt64 *value) { *value = drive.shown.blocks - 1; return kIOReturnSuccess; }

IOReturn A14NvmeDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action) return kIOReturnBadArgument;
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    const a14::NvmeDisk &d = drive.shown;
    if (!count || block >= d.blocks || count > d.blocks - block || buffer->getLength() < count * d.blockBytes) return kIOReturnBadArgument;
    Request *r = IOMallocType(Request);
    *r = {};
    r->buffer = buffer;
    r->completion = *completion;
    r->block = block;
    r->bytes = count * d.blockBytes;
    r->listed = true;
    buffer->retain();
    IOLockLock(drive.lock);
    (drive.last ? drive.last->next : drive.first) = r;
    drive.last = r;
    const bool idle = !drive.busy;
    Request *ended = pump();
    const bool look = drive.polling || idle;
    IOLockUnlock(drive.lock);
    answerAll(ended);
    // An idle worker sleeps long. Awake, it looks after this read even if no interrupt ever comes.
    if (look) wake();
    return kIOReturnSuccess;
}

// YogaBootLog.cpp, right before the power goes. The drive counts a power loss without this as an accident.
extern "C" A14_RARE void a14_nvme_farewell(void)
{
    if (!drive.online || !drive.lock || drive.resting) return;      // off already
    IOLockLock(drive.lock);
    drive.online = false;
    const bool ready = drive.nvme->farewell();
    IOLockUnlock(drive.lock);
    IOLog("A14 NVMe: ready for power off=%u\n", unsigned(ready));
}

extern "C" A14_RARE void a14_nvme_probe(void)
{
    unsigned mode = 1;
    PE_parse_boot_argn("a14-nvme", &mode, sizeof mode);
    if (!mode) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(begin, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
