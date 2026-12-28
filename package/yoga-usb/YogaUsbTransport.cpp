// SPDX-License-Identifier: MIT
#include "YogaUsbTransport.h"
#include "usb_msc.h"
#include "YogaReadCache.h"
#include "A14Rpmh.h"
#include "A14UsbTune.h"
#include "A14Adsp.h"
#include "A14DriveAway.h"
#include "A14BootReads.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/crc.h>
#include <pexpert/pexpert.h>

extern "C" void yoga_bootlog_start(void);
bool yogaStoreSync();
extern "C" void yoga_display_report(void) __attribute__((weak));
extern "C" void yoga_gpu_power_report(void);
extern "C" void yoga_gpu_cx_probe(void);
extern "C" void yoga_data_report(void) __attribute__((weak));
extern "C" void *yoga_ram_run_allocate(unsigned long bytes);
extern "C" void yoga_ram_run_free(void *run, unsigned long bytes);
extern "C" int a14_adsp_start(const uint8_t *file, uint32_t bytes, bool (*leave)(void *), void *context) __attribute__((weak));

namespace {
// UX3407QA USB-C ports (Linux x1-asus-zenbook-a14.dtsi). usb_1_ss2, the Yoga's boot
// port, only feeds the HDMI bridge here. The USB-A port sits behind the multiport
// controller and is not supported. Port 0 is the USB-C port nearest the display hinge.
constexpr IOPhysicalAddress kXhciBases[] = {0x0a600000, 0x0a800000};
constexpr IOByteCount kXhciBytes = 0xd000;     // xHCI, then the DWC3 registers from 0xc100 on
constexpr IOByteCount kArenaBytes = 1024 * 1024;
constexpr uint32_t kSectorsPerBlock = 4096 / YOGA_USB_SECTOR_BYTES;

yoga_usb_msc storage;
IOBufferMemoryDescriptor *arena;
IOMemoryMap *registers;
IOLock *ioLock;
uint64_t firstSector;
uint64_t endSector;
bool storageReady;
bool busy;
bool panicking;     // nothing can sleep any more
uint64_t logSector;
uint32_t logBlocks;
uint64_t storeSector;
uint32_t storeBlocks;
YogaReadCache readCache;
static_assert(YOGA_USB_READ_BYTES == 16 * 4096, "cache transport chunk");
uint32_t readersWaiting;     // for ioLock
uint64_t readCount, readBytes, readTime, readWait, readErrors;

// Data goes through ordinary cached memory. The arena is not cached, and copying 64 KB out of it took 0.7 ms on the A14, twice as long as
// the drive needs to send them.
void cacheData([[maybe_unused]] const uint8_t *data, [[maybe_unused]] uint32_t bytes)
{
#ifdef __arm64__        // not in tests/yoga-worker.cpp
    asm volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < bytes; i += 64) asm volatile("dc civac, %0" :: "r"(data + i) : "memory");
    asm volatile("dsb sy" ::: "memory");
#endif
}

// A sum of part `index` of the image as the drive sends it, 0 when it does not.
A14_USB_SMALL uint64_t sumPart(uint32_t index)
{
    const uint64_t sector = firstSector + UINT64_C(97) * 128 * index;
    if (sector + 128 > endSector || yoga_usb_msc_read(&storage, static_cast<uint32_t>(sector), 128)) return 0;
    uint64_t sum = 0xcbf29ce484222325;
    const auto *words = reinterpret_cast<const volatile uint64_t *>(storage.buffer);
    for (uint32_t i = 0; i < YOGA_USB_READ_BYTES / 8; ++i) sum = (sum ^ words[i]) * 0x100000001b3;
    return sum;
}

A14_USB_SMALL void useCachedData()
{
    unsigned enabled = 1;
    PE_parse_boot_argn("a14-usb-cached", &enabled, sizeof(enabled));
    if (!enabled) return;
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone), YOGA_USB_READ_BYTES, YOGA_USB_READ_BYTES);     // for good
    IOByteCount contiguous = 0;
    const uint64_t bus = memory && memory->prepare() == kIOReturnSuccess ? memory->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone) : 0;
    // The same parts both ways, so that a mistake about the caches shows here and not in a file.
    uint64_t sums[8];
    for (uint32_t i = 0; i < 8; ++i) sums[i] = sumPart(i);
    uint32_t wrong = contiguous < YOGA_USB_READ_BYTES ||
        yoga_usb_msc_use(&storage, static_cast<uint8_t *>(memory->getBytesNoCopy()), bus, cacheData);
    for (uint32_t i = 0; !wrong && i < 24; ++i) wrong = sumPart(i % 8) != sums[i % 8];
    if (wrong) yoga_usb_msc_use(&storage, nullptr, 0, nullptr);
    printf("A14 USB: data goes through %s memory\n", wrong ? "uncached" : "cached");
}

// What A14UsbTune.h needs of the hardware. It runs once, before anything else uses the drive.
struct TuneBus {
    struct Window {
        volatile uint32_t *va = nullptr;
        A14_USB_SMALL bool open(uint64_t base, uint64_t size) {
            IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
            IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
            if (memory) memory->release();
            if (map) va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
            return va != nullptr;
        }
        uint32_t read(uint32_t reg) const { return va[reg / 4]; }
        void write(uint32_t reg, uint32_t value) const { va[reg / 4] = value; }
    };
    unsigned port = 0;
    uint64_t next = 0;      // sector
    Window gcc;
    A14Rpmh<Window> power{"A14 USB"};
    A14_USB_SMALL uint32_t core(uint32_t reg) { return xhci_rd32(registers->getVirtualAddress() + reg); }
    A14_USB_SMALL void core(uint32_t reg, uint32_t value) { xhci_wr32(registers->getVirtualAddress() + reg, value); }
    A14_USB_SMALL bool read(uint32_t kilobytes, uint32_t &us) {
        const uint64_t before = storage.read_payload;
        if (next + kilobytes * 2 > endSector ||
            yoga_usb_msc_read(&storage, static_cast<uint32_t>(next), kilobytes * 2)) return false;
        next += kilobytes * 2;
        us = static_cast<uint32_t>(storage.read_payload - before);
        return true;
    }
    // The way from the USB controllers to memory (Linux: usb-ddr, 2.5 GB/s at most; its other parts are shared and already fast).
    A14_USB_SMALL bool vote() {
        return power.open() && power.bus("SN4", 5000000);
    }
    // gcc-x1e80100.c: gcc_usb30_prim/sec_master_clk_src, 200 MHz = GPLL0 (600 MHz) / 3.
    A14_USB_SMALL bool clock() {
        if (!gcc.open(0x100000, 0x1f0000)) return false;
        const uint32_t at = port ? 0xa102c : 0x3902c, wanted = 1u << 8 | 5, now = gcc.read(at + 4);
        const uint32_t source = now >> 8 & 7, half = now & 31;
        const uint32_t mhz = (source == 1 ? 600 : source == 6 ? 300 : 19) * 2 / (half ? half + 1 : 2);
        printf("A14 USB: controller clock command=%x source and divider=%x, about %u MHz\n", gcc.read(at), now, mhz);
        if (mhz >= 200 || (source && source != 1 && source != 6)) return false;
        gcc.write(0x52030, gcc.read(0x52030) | 1);      // GPLL0 stays on for the processor
        IODelay(200);
        gcc.write(at + 4, wanted);
        gcc.write(at, 1);
        for (unsigned i = 0; i < 500 && (gcc.read(at) & 1); ++i) IODelay(1);
        printf("A14 USB: controller clock is now command=%x source and divider=%x\n", gcc.read(at), gcc.read(at + 4));
        return true;
    }
    template<class... T> void say(const char *format, T... values) { printf(format, values...); }
};
// Nobody runs constructors for this file, so the compiler has to fill them in.
__attribute__((require_constant_initialization)) TuneBus tuneBus;
__attribute__((require_constant_initialization)) A14UsbTune::Tuner<TuneBus> tuner{tuneBus};

A14_USB_SMALL void tuneUsb(unsigned port)
{
    unsigned enabled = 1;
    PE_parse_boot_argn("a14-usb-tune", &enabled, sizeof(enabled));
    if (!enabled) return;
    const uint32_t patience = storage.timeout_us;
    storage.timeout_us = 2000000;
    storage.restarting = [] { tuner.restarting(); };
    tuneBus.port = port;
    // From the middle of the image, which nothing has read yet.
    tuneBus.next = (firstSector + (endSector - firstSector) / 2) & ~UINT64_C(127);
    tuner.run();
    storage.timeout_us = patience;
    if (!readCache.data) return;
    const uint64_t start = xhci_now_us();
    for (unsigned i = 0; i < 16; ++i) memcpy(readCache.data + i * YOGA_USB_READ_BYTES, storage.buffer, YOGA_USB_READ_BYTES);
    printf("A14 USB speed: 64 KB out of the transfer buffer in %llu us\n", (unsigned long long)(xhci_now_us() - start) / 16);
}

// The audio processor needs another program for sound (A14Audio.cpp), and takes the USB-C drive away while it starts. So this comes before
// anything else uses the drive.
struct AdspDrive {
    uint64_t sector = 0;
    uint8_t *file = nullptr;
    A14_USB_SMALL uint64_t now() const { return xhci_now_us() / 1000; }
    A14_USB_SMALL void sleep(uint32_t ms) const { IOSleep(ms); }
    A14_USB_SMALL uint32_t restarts() const { return storage.restarts; }
    A14_USB_SMALL bool read() const { return !yoga_usb_msc_read(&storage, static_cast<uint32_t>(sector), kSectorsPerBlock); }
    // The mark in the file: 1 while the drive may be away, so that a start that loses it for good happens once.
    A14_USB_SMALL bool mark(uint8_t value) const {
        memcpy(storage.buffer, file, 4096);
        storage.buffer[a14::AdspFiles::kMarkAt] = value;
        return !yoga_usb_msc_write(&storage, static_cast<uint32_t>(sector), kSectorsPerBlock) && !yoga_usb_msc_sync(&storage);
    }
    A14_USB_SMALL static bool leave(void *context) {
        if (!static_cast<AdspDrive *>(context)->mark(1)) return false;
        IOSleep(300);       // a stick may write a little after it says that it is done
        xhci_stop(&storage.controller);
        storage.lost = 1;   // the next read starts it again
        return true;
    }
};

// False when the drive does not come back.
A14_USB_SMALL bool startSound()
{
    AdspDrive drive;
    a14::AdspFiles files;
    if (!a14_adsp_start || !PE_parse_boot_argn("a14-adsp-lba", &drive.sector, sizeof(drive.sector)) || !drive.sector ||
        drive.sector % kSectorsPerBlock || drive.sector >= storage.sectors || !drive.read()) return true;
    if (!files.open(storage.buffer) || files.bytes() / YOGA_USB_SECTOR_BYTES > storage.sectors - drive.sector) {
        printf("A14 audio: no firmware file at sector %llu\n", (unsigned long long)drive.sector);
        return true;
    }
    const uint32_t bytes = files.bytes();
    drive.file = static_cast<uint8_t *>(IOMalloc(bytes));
    if (!drive.file) return true;
    bool whole = true;
    for (uint32_t at = 0; whole && at < bytes; at += YOGA_USB_READ_BYTES) {
        const uint32_t part = bytes - at < YOGA_USB_READ_BYTES ? bytes - at : YOGA_USB_READ_BYTES;
        whole = !yoga_usb_msc_read(&storage, static_cast<uint32_t>(drive.sector + at / YOGA_USB_SECTOR_BYTES), part / YOGA_USB_SECTOR_BYTES);
        if (whole) memcpy(drive.file + at, storage.buffer, part);
    }
    bool back = true;
    if (whole) {
        const uint32_t patience = storage.timeout_us, before = storage.restarts;
        const int result = a14_adsp_start(drive.file, bytes, AdspDrive::leave, &drive);
        if (result) {
            const uint64_t start = drive.now();
            storage.timeout_us = 1000000;
            uint32_t steady = 0;
            back = a14DriveIsBack(drive, steady);
            storage.timeout_us = patience;
            const bool cleared = back && drive.mark(0);
            printf("A14 audio: started=%d, drive back=%u after %llu ms, for good from %u ms, %u restarts, mark cleared=%u\n", result, unsigned(back),
                   (unsigned long long)(drive.now() - start), steady, storage.restarts - before, unsigned(cleared));
        }
    }
    IOFree(drive.file, bytes);
    return back;
}

bool claimBus()
{
    return !__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE);
}

// Normal I/O holds ioLock. Only the nonblocking panic snapshot can still
// own the DMA buffer, and that path never waits for ioLock. Once a panic has
// started it is the only user.
bool claimNormalBus()
{
    for (unsigned ms = 0; ms < 1500; ++ms) {
        if (!__atomic_load_n(&panicking, __ATOMIC_RELAXED) && claimBus()) return true;
        IOSleep(1);
    }
    return claimBus();
}

void releaseBus()
{
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
}

// A long job of ours, in many parts. Whoever waits for a read goes first.
A14_USB_SMALL void letReadersPass()
{
    for (unsigned ms = 0; ms < 20 && __atomic_load_n(&readersWaiting, __ATOMIC_RELAXED); ++ms) IOSleep(1);
}

// Up to 16 blocks of the drive. `urgent`: macOS waits for it, so our own long jobs step aside.
A14_USB_SMALL bool driveIO(bool write, uint64_t sector, uint8_t *data, uint32_t count, bool urgent)
{
    if (urgent) __atomic_fetch_add(&readersWaiting, 1, __ATOMIC_RELAXED);
    IOLockLock(ioLock);
    if (urgent) __atomic_fetch_sub(&readersWaiting, 1, __ATOMIC_RELAXED);
    if (!claimNormalBus()) { IOLockUnlock(ioLock); return false; }
    const auto lba = static_cast<uint32_t>(sector);
    if (write) memcpy(storage.buffer, data, count * 4096);
    const bool ok = !(write ? yoga_usb_msc_write(&storage, lba, count * kSectorsPerBlock)
                            : yoga_usb_msc_read(&storage, lba, count * kSectorsPerBlock));
    if (ok && !write) memcpy(data, storage.buffer, count * 4096);
    releaseBus();
    IOLockUnlock(ioLock);
    return ok;
}

}  // namespace

// A mark in the header of a14-adsp.bin while macOS runs, for a step that may hang the machine, which must not do so at every start: the byte
// at `at`, which becomes `value` unless that is negative. Takes a while, and needs a thread that may sleep. Answers what the byte is now, or
// -1 when the drive did not take it. The marks share one block, so only one caller at a time reads, changes and writes it.
extern "C" A14_USB_SMALL int a14_drive_mark(uint32_t at, int value)
{
    static uint32_t taken;
    uint64_t sector = 0;
    a14::AdspFiles files;
    if (at >= 4096 || !storageReady || !PE_parse_boot_argn("a14-adsp-lba", &sector, sizeof(sector)) || !sector || sector % kSectorsPerBlock ||
        sector >= storage.sectors) return -1;
    auto *block = static_cast<uint8_t *>(IOMalloc(4096));
    if (!block) return -1;
    while (__atomic_exchange_n(&taken, 1u, __ATOMIC_ACQUIRE)) IOSleep(1);
    int now = driveIO(false, sector, block, 1, false) && files.open(block) ? block[at] : -1;
    if (now >= 0 && value >= 0 && now != value) {
        block[at] = uint8_t(value);
        now = driveIO(true, sector, block, 1, false) && yogaStoreSync() ? value : -1;
    }
    __atomic_store_n(&taken, 0u, __ATOMIC_RELEASE);
    IOFree(block, 4096);
    return now;
}

// A file that tools/deploy-usb-root.ps1 put on the drive for another driver and named in the header of a14-adsp.bin: the 8 bytes at `at`
// there are the sector of its first block, 0 for none. Reads `count` blocks of 4096 bytes from the file's block `block` on. Takes a while,
// and needs a thread that may sleep. False when there is no such file, or when the drive did not give the blocks.
extern "C" A14_USB_SMALL bool a14_drive_file(uint32_t at, uint32_t block, uint8_t *to, uint32_t count)
{
    uint64_t sector = 0, first = 0;
    a14::AdspFiles files;
    if (at > 4096 - 8 || !storageReady || !PE_parse_boot_argn("a14-adsp-lba", &sector, sizeof(sector)) || !sector || sector % kSectorsPerBlock ||
        sector >= storage.sectors) return false;
    auto *head = static_cast<uint8_t *>(IOMalloc(4096));
    if (!head) return false;
    if (driveIO(false, sector, head, 1, false) && files.open(head)) memcpy(&first, head + at, 8);
    IOFree(head, 4096);
    if (!first || first % kSectorsPerBlock || first >= storage.sectors) return false;
    const uint64_t blocks = (storage.sectors - first) / kSectorsPerBlock;
    if (block >= blocks || count > blocks - block) return false;
    for (uint32_t done = 0; done < count;) {
        const uint32_t part = count - done < 16 ? count - done : 16;
        letReadersPass();
        if (!driveIO(false, first + uint64_t(block + done) * kSectorsPerBlock, to + size_t(done) * 4096, part, false)) return false;
        done += part;
    }
    return true;
}

// The mark of the sound start (AdspDrive::mark): the next start finds 1 and leaves sound out. False when the drive did not take it.
extern "C" A14_USB_SMALL bool a14_sound_mark(bool on)
{
    return a14_drive_mark(a14::AdspFiles::kMarkAt, on) >= 0;
}

namespace {
// Reads ahead what earlier starts needed (A14BootReads.h).
struct ReadsBus {
    IOLock *mutex;
    uint64_t sector;        // the list's file
    void lock() { IOLockLock(mutex); }
    void unlock() { IOLockUnlock(mutex); }
    A14_USB_SMALL void *allocate(uint32_t bytes) { return yoga_ram_run_allocate(bytes); }
    A14_USB_SMALL void free(void *p, uint32_t bytes) { yoga_ram_run_free(p, bytes); }
    A14_USB_SMALL bool load(uint64_t block, uint32_t count, uint8_t *to) { return driveIO(false, block * kSectorsPerBlock, to, count, false); }
    A14_USB_SMALL bool file(bool write, uint32_t block, uint8_t *data, uint32_t count) {
        if (write) {
            if (storeBlocks && sector < storeSector + uint64_t(storeBlocks) * kSectorsPerBlock &&
                storeSector < sector + a14::ReadsHeader::kFileBlocks * kSectorsPerBlock) return false;
            letReadersPass();
        }
        return driveIO(write, sector + block * kSectorsPerBlock, data, count, false);
    }
    A14_USB_SMALL bool sync() { return yogaStoreSync(); }
    A14_USB_SMALL uint32_t crc(const void *data, uint32_t bytes) { return crc32(0, data, bytes); }
    A14_USB_SMALL void report(uint32_t entries, bool ok) { printf("A14 reads: list saved=%d, %u parts\n", ok, entries); }
    uint64_t now() { return xhci_now_us(); }
    // While somebody always waits, this still gets a few reads done for each turn of theirs.
    void sleep(uint32_t ms) { if (ms || __atomic_load_n(&readersWaiting, __ATOMIC_RELAXED)) IOSleep(ms ? ms : 1); }
};
ReadsBus readsBus;
__attribute__((require_constant_initialization)) a14::BootReads<ReadsBus> bootReads{readsBus};

A14_USB_SMALL void startBootReads()
{
    constexpr uint64_t kSectors = a14::ReadsHeader::kFileBlocks * kSectorsPerBlock;
    uint64_t lba = 0;
    if (!PE_parse_boot_argn("a14-reads-lba", &lba, sizeof(lba))) return;
    // It lies outside the volume and the log, and says itself where it is. The store is not open yet; ReadsBus::file looks at that one.
    readsBus.sector = lba;
    readsBus.mutex = IOLockAlloc();
    thread_t thread = nullptr;
    const bool ok = lba && !(lba % kSectorsPerBlock) && kSectors <= storage.sectors && lba <= storage.sectors - kSectors &&
        !(lba < endSector && firstSector < lba + kSectors) &&
        !(lba < logSector + logBlocks * kSectorsPerBlock && logSector < lba + kSectors) &&
        readsBus.mutex &&
        bootReads.open(lba, firstSector / kSectorsPerBlock, (endSector - firstSector) / kSectorsPerBlock);
    if (ok && kernel_thread_start([](void *, wait_result_t) { bootReads.run(); }, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    printf("A14 reads: list at sector %llu %s, %u parts of the volume to read ahead\n", (unsigned long long)lba,
           ok ? "is good" : "refused", bootReads.listed());
}
}

extern "C" uint32_t xhci_rd32(uintptr_t address)
{
    return *reinterpret_cast<volatile uint32_t *>(address);
}

extern "C" void xhci_wr32(uintptr_t address, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(address) = value;
}

extern "C" uint64_t xhci_rd64(uintptr_t address)
{
    return *reinterpret_cast<volatile uint64_t *>(address);
}

extern "C" void xhci_wr64(uintptr_t address, uint64_t value)
{
    *reinterpret_cast<volatile uint64_t *>(address) = value;
}

extern "C" void xhci_delay_us(uint64_t us)
{
    if (us >= 1000 && !__atomic_load_n(&panicking, __ATOMIC_RELAXED)) {
        IOSleep(static_cast<unsigned>(us / 1000));
        us %= 1000;
    }
    if (us) IODelay(static_cast<unsigned>(us));
}

// Ticks spent asleep (A14Sleep.cpp). A transfer that was going on when the system fell asleep must not look late after the wake: that
// would restart the drive.
extern "C" volatile uint64_t a14_asleep_ticks = 0;
extern "C" uint64_t xhci_now_us(void)
{
    uint64_t ticks;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    ticks -= a14_asleep_ticks;
    // Hamoa's 19.2 MHz architectural counter, independent of the CPU clock.
    return (ticks / 96) * 5 + (ticks % 96) * 5 / 96;
}

A14_USB_SMALL bool yogaUsbStart(const char **reason)
{
    if (storageReady) return true;
    uint64_t sectors = 0;
    if (!PE_parse_boot_argn("yoga-usb-root-lba", &firstSector, sizeof(firstSector)) ||
        !PE_parse_boot_argn("yoga-usb-root-sectors", &sectors, sizeof(sectors)) ||
        !firstSector || !sectors || (firstSector | sectors) % kSectorsPerBlock ||
        firstSector > UINT32_MAX || sectors > UINT32_MAX - firstSector) {
        *reason = "Yoga USB root extent missing or unaligned";
        return false;
    }
    endSector = firstSector + sectors;
    unsigned port = 0;
    PE_parse_boot_argn("a14-usb-port", &port, sizeof(port));
    if (port >= sizeof(kXhciBases) / sizeof(kXhciBases[0])) {
        *reason = "a14-usb-port must be 0 (nearest the hinge) or 1 (nearest the user)";
        return false;
    }
    printf("A14 USB: root on USB-C port %u, xHCI %#llx\n", port, (unsigned long long)kXhciBases[port]);
    IODeviceMemory *mmio = IODeviceMemory::withRange(kXhciBases[port], kXhciBytes);
    if (mmio) {
        registers = mmio->map(kIOMapAnywhere | kIOMapInhibitCache);
        mmio->release();
    }
    if (!registers) {
        *reason = "A14 USB-C xHCI MMIO map failed";
        return false;
    }

    // The firmware leaves this controller's DMA domain available across EBS.
    // Keep one coherent physical arena pinned for the lifetime of the driver.
    arena = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMapInhibitCache) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
        kArenaBytes, YOGA_USB_READ_BYTES);
    if (!arena || arena->prepare() != kIOReturnSuccess) {
        *reason = "A14 USB-C xHCI DMA allocation failed";
        return false;
    }
    IOByteCount contiguous = 0;
    const uint64_t bus = arena->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    ioLock = IOLockAlloc();
    if (!bus || bus % YOGA_USB_READ_BYTES || contiguous < kArenaBytes || !ioLock) {
        *reason = "A14 USB-C xHCI DMA arena is not contiguous and aligned";
        return false;
    }
    auto *memory = static_cast<uint8_t *>(arena->getBytesNoCopy());
    if (yoga_usb_msc_start(&storage, registers->getVirtualAddress(), memory, bus, kArenaBytes)) {
        printf("Yoga USB: xHCI init step %u, storage step %u\n", storage.controller.stats.init_step, storage.step);
        *reason = "A14 USB-C xHCI or USB mass storage initialization failed";
        return false;
    }
    if (endSector > storage.sectors) {
        *reason = "Yoga USB root extent exceeds the attached disk";
        return false;
    }
    readCache.data = static_cast<uint8_t *>(IOMalloc(4096 * YogaReadCache::slots));
    useCachedData();
    if (!startSound()) {
        *reason = "The USB drive did not come back after the sound start. Start again: that step is left out next time";
        return false;
    }
    tuneUsb(port);
    printf("Yoga USB: port speed ID=%u cache KiB=%u burst_out=%u burst_in=%u\n", storage.device.speed,
           readCache.data ? 4u * YogaReadCache::slots : 0u, storage.burst[0], storage.burst[1]);
    storageReady = true;
    printf("Yoga USB: xHCI ready, %u sectors, root [%llu, %llu)\n",
           storage.sectors, (unsigned long long)firstSector, (unsigned long long)endSector);
    yoga_bootlog_start();
    startBootReads();
    return true;
}

bool yogaUsbRootRange(uint64_t *first, uint64_t *last, const char **reason)
{
    if (!storageReady) {
        *reason = "Yoga USB root extent is unavailable";
        return false;
    }
    *first = firstSector / kSectorsPerBlock;
    *last = endSector / kSectorsPerBlock - 1;
    return true;
}

IOReturn yogaUsbRead4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *buffer)
{
    const uint64_t sector = lba * kSectorsPerBlock;
    const uint64_t count = static_cast<uint64_t>(blocks) * kSectorsPerBlock;
    if (!storageReady || lun || !blocks || !buffer || lba > UINT32_MAX / kSectorsPerBlock ||
        sector < firstSector || sector >= endSector || count > endSector - sector) {
        return kIOReturnBadArgument;
    }
    if (bootReads.take(lba, blocks, static_cast<uint8_t *>(buffer))) return kIOReturnSuccess;
    const uint64_t entered = xhci_now_us();
    __atomic_fetch_add(&readersWaiting, 1, __ATOMIC_RELAXED);
    IOLockLock(ioLock);
    __atomic_fetch_sub(&readersWaiting, 1, __ATOMIC_RELAXED);
    const uint64_t acquired = xhci_now_us();
    if (bootReads.take(lba, blocks, static_cast<uint8_t *>(buffer), true)) {     // it came while this waited
        IOLockUnlock(ioLock);
        return kIOReturnSuccess;
    }
    if (!claimNormalBus()) {
        IOLockUnlock(ioLock);
        return kIOReturnBusy;
    }
    auto fetch = [](uint64_t at, uint32_t n) {
        return yoga_usb_msc_read(&storage, static_cast<uint32_t>(at * kSectorsPerBlock),
                                 n * kSectorsPerBlock) == 0;
    };
    const uint32_t done = readCache.read(lba, blocks, endSector / kSectorsPerBlock,
                                         static_cast<uint8_t *>(buffer), storage.buffer, fetch);
    const IOReturn result = done == blocks ? kIOReturnSuccess : kIOReturnIOError;
    __atomic_fetch_add(&readCount, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readBytes, done * 4096ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readWait, acquired - entered, __ATOMIC_RELAXED);
    __atomic_fetch_add(&readTime, xhci_now_us() - acquired, __ATOMIC_RELAXED);
    if (result) __atomic_fetch_add(&readErrors, 1, __ATOMIC_RELAXED);
    releaseBus();
    IOLockUnlock(ioLock);
    return result;
}

bool yogaUsbLogOpen(uint64_t lba, uint32_t blocks, const uint8_t identity[16])
{
    const uint64_t sectors = static_cast<uint64_t>(blocks) * kSectorsPerBlock;
    if (!storageReady || !lba || (lba % kSectorsPerBlock) || lba >= storage.sectors ||
        sectors > storage.sectors - lba || (lba < endSector && firstSector < lba + sectors)) return false;
    if (yoga_usb_msc_read(&storage, static_cast<uint32_t>(lba), kSectorsPerBlock)) return false;

    uint8_t header[28];
    const volatile uint8_t *dma = storage.buffer;
    for (unsigned i = 0; i < sizeof(header); ++i) header[i] = dma[i];
    if (memcmp(header, "YOGALOG1", 8) || memcmp(header + 8, identity, 16)) return false;
    uint32_t declaredBlocks;
    memcpy(&declaredBlocks, header + 24, sizeof(declaredBlocks));
    if (declaredBlocks != blocks) return false;
    logSector = lba;
    logBlocks = blocks;
    return true;
}

bool yogaUsbLogLock(bool panic, bool queue, bool stopped)
{
    if (!logBlocks) return false;
    if (panic) {
        // Never sleep. A transfer of a running CPU ends within milliseconds.
        __atomic_store_n(&panicking, true, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < 1000; ++i) {
            if (claimBus()) return true;
            IODelay(50);
        }
        if (!stopped) return false;
        // Its CPU was stopped in the middle, so it never will end, and what the
        // drive expects next is unknown. Take the transport and start it again.
        storage.timeout_us = 3000000;
        return yoga_usb_msc_restart(&storage) == 0;
    }
    // Only the dedicated snapshot thread may queue behind normal I/O.
    // The critical-exit hook has its own bounded try-lock budget.
    if (queue) IOLockLock(ioLock);
    else if (!IOLockTryLock(ioLock)) return false;
    if (!__atomic_load_n(&panicking, __ATOMIC_RELAXED) && claimBus()) return true;
    IOLockUnlock(ioLock);
    return false;
}

void yogaUsbLogUnlock(bool panic)
{
    releaseBus();
    if (!panic) IOLockUnlock(ioLock);
}

bool yogaUsbLogRead(uint32_t block, uint8_t *bytes, uint32_t count)
{
    if (!count || block >= logBlocks || count > logBlocks - block || count > YOGA_USB_READ_BYTES / 4096 ||
        yoga_usb_msc_read(&storage, static_cast<uint32_t>(logSector + block * kSectorsPerBlock),
                          count * kSectorsPerBlock)) return false;
    memcpy(bytes, storage.buffer, count * 4096);
    return true;
}

bool yogaUsbLogWrite(uint32_t block, const uint8_t *bytes, uint32_t count)
{
    if (!block || !count || block >= logBlocks || count > logBlocks - block ||
        count > YOGA_USB_READ_BYTES / 4096) return false;
    memcpy(storage.buffer, bytes, count * 4096);
    return yoga_usb_msc_write(&storage, static_cast<uint32_t>(logSector + block * kSectorsPerBlock),
                              count * kSectorsPerBlock) == 0;
}

bool yogaUsbLogSync()
{
    return yoga_usb_msc_sync(&storage) == 0;
}

namespace {
uint8_t **storeInMemory;    // the emulator has no drive: runs of 1 MiB (YogaSwapTest.h)

bool testStoreIO(bool write, uint32_t block, uint8_t *data, uint32_t count)
{
    for (; count; --count, ++block, data += 4096) {
        uint8_t *&run = storeInMemory[block / 256];
        if (!run) {
            if (!(run = static_cast<uint8_t *>(yoga_ram_run_allocate(1 << 20)))) return false;
            memset(run, 0, 1 << 20);
        }
        if (write) memcpy(run + block % 256 * 4096, data, 4096);
        else memcpy(data, run + block % 256 * 4096, 4096);
    }
    return true;
}
}

// The file deploy-usb.ps1 made for the Data disk (YogaDataStore.h). Its first block says where it is and how
// long, so a boot argument that points anywhere else is refused.
A14_USB_SMALL bool yogaStoreOpen(uint32_t &blocks, bool &enabled)
{
    uint64_t lba = 0;
    enabled = false;
    unsigned test = 0;
    if (!storageReady && PE_parse_boot_argn("a14-swap-test", &test, sizeof(test)) && test == 1) {
        storeBlocks = blocks = 100000;
        if (!storeInMemory) storeInMemory = static_cast<uint8_t **>(IOMallocZero((storeBlocks / 256 + 1) * sizeof(uint8_t *)));
        return enabled = storeInMemory;
    }
    if (!PE_parse_boot_argn("yoga-store-lba", &lba, sizeof(lba))) return true;
    if (!storageReady || !logBlocks || !lba || lba % kSectorsPerBlock || lba >= storage.sectors) return false;

    uint8_t header[24];
    IOLockLock(ioLock);
    if (!claimNormalBus()) { IOLockUnlock(ioLock); return false; }
    const bool ok = !yoga_usb_msc_read(&storage, static_cast<uint32_t>(lba), kSectorsPerBlock);
    const volatile uint8_t *dma = storage.buffer;
    for (unsigned i = 0; ok && i < sizeof(header); ++i) header[i] = dma[i];
    releaseBus();
    IOLockUnlock(ioLock);
    uint64_t declared, count;
    if (ok) {
        memcpy(&declared, header + 8, sizeof(declared));
        memcpy(&count, header + 16, sizeof(count));
    }
    if (!ok || memcmp(header, "YOGASTR1", 8) || declared != lba || !count ||
        count > (storage.sectors - lba) / kSectorsPerBlock) return false;
    const uint64_t end = lba + count * kSectorsPerBlock;
    if ((lba < endSector && firstSector < end) ||
        (lba < logSector + logBlocks * kSectorsPerBlock && logSector < end)) return false;
    storeSector = lba;
    storeBlocks = blocks = static_cast<uint32_t>(count);
    return enabled = true;
}

bool yogaStoreIO(bool write, uint32_t block, uint8_t *data, uint32_t count)
{
    // Block 0 is not ours to change.
    if (!storeBlocks || !block || !count || !data || block >= storeBlocks || count > storeBlocks - block ||
        count > YOGA_USB_READ_BYTES / 4096) return false;
    if (storeInMemory) return testStoreIO(write, block, data, count);
    if (write) letReadersPass();
    return driveIO(write, storeSector + uint64_t(block) * kSectorsPerBlock, data, count, !write);
}

bool yogaStoreSync()
{
    if (storeInMemory) return true;
    IOLockLock(ioLock);
    if (!claimNormalBus()) { IOLockUnlock(ioLock); return false; }
    const bool ok = !yoga_usb_msc_sync(&storage);
    releaseBus();
    IOLockUnlock(ioLock);
    return ok;
}

uint32_t yogaStoreRestarts()
{
    return __atomic_load_n(&storage.restarts, __ATOMIC_RELAXED);
}

uint64_t yogaStoreNow()
{
    return xhci_now_us();
}

extern "C" bool yoga_usb_read_zap(uint8_t *buf, uint32_t maxBytes, uint32_t *outBytes)
{
    if (outBytes) *outBytes = 0;
    if (!buf || maxBytes < 52u) return false;
    uint64_t lba = 0;
    uint32_t bytes = 0;
    const bool hasLba = PE_parse_boot_argn("yoga-zap-lba", &lba, sizeof(lba));
    const bool hasLen = PE_parse_boot_argn("yoga-zap-bytes", &bytes, sizeof(bytes));
    if (!hasLba || !hasLen || !storageReady || !lba || (lba % kSectorsPerBlock) != 0 ||
        bytes < 52u || bytes > maxBytes || bytes > 16384u) return false;
    const uint32_t sectors = ((bytes + 4095u) & ~4095u) / 512u;
    if (!sectors || sectors > YOGA_USB_READ_BYTES / 512u || lba > UINT32_MAX - (sectors - 1u) ||
        lba >= storage.sectors || sectors > storage.sectors - lba ||
        (lba < endSector && firstSector < lba + sectors) ||
        (logBlocks && lba < logSector + logBlocks * kSectorsPerBlock && logSector < lba + sectors) ||
        (storeBlocks && lba < storeSector + uint64_t(storeBlocks) * kSectorsPerBlock && storeSector < lba + sectors)) {
        return false;
    }
    IOLockLock(ioLock);
    if (!claimNormalBus()) { IOLockUnlock(ioLock); return false; }
    const bool ok = (yoga_usb_msc_read(&storage, static_cast<uint32_t>(lba), static_cast<uint16_t>(sectors)) == 0);
    if (ok) {
        memcpy(buf, storage.buffer, bytes);
        if (outBytes) *outBytes = bytes;
    }
    releaseBus();
    IOLockUnlock(ioLock);
    return ok;
}

#include "YogaTelemetry.h"
#include "YogaAdreno.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSData.h>

static void yogaProbeGraphics()
{
    auto *node = IORegistryEntry::fromPath("/chosen/yoga-gpu", gIODTPlane);
    if (!node) {
        printf("Yoga GPU: ADT resources absent\n");
        return;
    }
    const char *invalid = YogaAdreno::probe([&](const char *key, uint32_t &value) {
        auto *property = OSDynamicCast(OSData, node->getProperty(key));
        if (!property || property->getLength() != sizeof(value)) return false;
        memcpy(&value, property->getBytesNoCopy(), sizeof(value));
        return true;
    });
    node->release();
    if (invalid) printf("Yoga GPU: incompatible resource %s\n", invalid);
    else printf("Yoga GPU: X1-45 43030c00 ADT matched, GMU/SMMU not started\n");
}

static int yogaServiceCount(const char *name)
{
    OSDictionary *matching = IOService::serviceMatching(name);
    OSIterator *it = matching ? IOService::getMatchingServices(matching) : nullptr;
    if (matching) matching->release();
    if (!it) return -1;
    unsigned count = 0;
    while (it->getNextObject()) ++count;
    it->release();
    return count;
}

extern "C" {
extern volatile uint64_t ml_cpu_up_processors;
extern volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_cpu_init_completed;
extern volatile uint64_t native_data_io_reads, native_data_io_writes, native_ram_block_failures;
extern volatile uint64_t native_data_io_write_bytes, native_ram_block_resident_bytes;
extern volatile uint64_t yoga_data_discarded_bytes, yoga_data_runs;
void yoga_memory_report(bool zones);
}

namespace {
// Purwa: two clusters of four cores.
constexpr unsigned kClusters = 2;
YogaDemand policy[kClusters];
YogaCoreSample samples[kClusters][4];
bool collecting;
IOMemoryMap *sensors[kClusters];
IOMemoryMap *channel;

IOMemoryMap *mapStatus(IOPhysicalAddress base)
{
    auto *descriptor = IODeviceMemory::withRange(base, 4096);
    if (!descriptor) return nullptr;
    auto *mapping = descriptor->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    descriptor->release();
    return mapping;
}

uint32_t readStatus(IOMemoryMap *mapping, unsigned offset)
{
    return *reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress() + offset);
}
}

// rtclock_intr runs on the sampled CPU with IRQs masked. Never enable counters
// here. Absent AMU or frozen firmware counters produce no MHz sample.
extern "C" void yoga_clock_sample(void)
{
    if (!__atomic_load_n(&collecting, __ATOMIC_RELAXED)) return;
    uint64_t id, features;
    asm volatile("mrs %0, mpidr_el1" : "=r"(id));
    unsigned cluster = (id >> 16) & 255, core = (id >> 8) & 255;
    if (cluster >= kClusters || core >= 4) return;
    auto &sample = samples[cluster][core];
    const uint64_t now = xhci_now_us();
    if (now - sample.previous < 50000) return;
    asm volatile("mrs %0, id_aa64pfr0_el1" : "=r"(features));
    if (((features >> 44) & 15) == 0) {
        sample.previous = now;
        return;
    }
    uint64_t cycles, reference;
    asm volatile("mrs %0, S3_3_C13_C4_0\n\tmrs %1, S3_3_C13_C4_1"
                 : "=r"(cycles), "=r"(reference));
    sample.update(now, cycles, reference);
}

A14_USB_SMALL void yogaSampleReport()
{
    static uint64_t reports;
    const uint64_t current = reports + 1;
    yogaSampleProgress(current, 1);
    if (current >= 30) {
        const uint64_t writer = yogaWriterProgress();
        printf("Yoga live: report=%llu writer=%llu stage=%u\n",
               (unsigned long long)current, (unsigned long long)(writer >> 8), (unsigned)(writer & 255));
    }
    if (!reports) {
        yogaProbeGraphics();
        // The sampler runs for the lifetime of the transport. Keep
        // its four read-only maps across the switch to slow sampling.
        // X1P42100 TM0..1 (same blocks as X1E80100), CPU top/bottom channels 1..8 and CPUSS 9..10.
        // Snapintosh run173 LEVEL_GET is a raw level, not a frequency.
        for (unsigned c = 0; c < kClusters; ++c) sensors[c] = mapStatus(0x0c271000 + 4096 * c);
        channel = mapStatus(0x17430000);
        __atomic_store_n(&collecting, true, __ATOMIC_RELEASE);
    }
    // Start live Adreno X1-85 bring-up at report=2 (~10s, after IOSurfaceRoot
    // and NativeLegacyDisplay attach, before WindowServer launches at ~24s).
    if (current == 2 && !yogaCriticalPending()) {
        yogaSampleProgress(current, 21);
        yoga_gpu_cx_probe();
    }
    yoga_memory_report(current % 5 == 1 || current > 45);
    if (current % 5 == 1 || storage.restarts || storage.longest_us >= 1000000)
        printf("Yoga USB: longest wait %u us, restarts %u, failed %u, read errors %llu, flush command %s (%x)\n", storage.longest_us,
               storage.restarts, storage.restart_failures, (unsigned long long)readErrors,
               storage.sync_unsupported ? "refused" : "taken", storage.sync_sense);
    if (yoga_data_report) yoga_data_report();
    printf("Yoga Data: disk in memory %llu MB, written %llu MB, discarded %llu MB, runs %llu\n",
           (unsigned long long)(native_ram_block_resident_bytes >> 20), (unsigned long long)(native_data_io_write_bytes >> 20),
           (unsigned long long)(yoga_data_discarded_bytes >> 20), (unsigned long long)yoga_data_runs);
    yogaSampleProgress(current, 2);
    if ((reports >= 30 || reports % 10 == 0) && yoga_display_report)
        yoga_display_report();
    yogaSampleProgress(current, 3);
    if (reports == 5 || reports == 10 || reports == 20 ||
        (reports >= 30 && (reports == 31 || reports % 5 == 0)))
        yoga_gpu_power_report();
    yogaSampleProgress(current, 4);
    if (reports % 10 == 0 || reports == 45) {
        printf("Yoga services: IOWatchdog=%d IOMobileFramebuffer=%d\n",
               yogaServiceCount("IOWatchdog"), yogaServiceCount("IOMobileFramebuffer"));
        printf("Yoga services: AppleKeyStore=%d IOSurfaceRoot=%d IOFramebuffer=%d IOAccelerator=%d IOAES=%d IOEth=%d\n",
               yogaServiceCount("AppleKeyStore"), yogaServiceCount("IOSurfaceRoot"),
               yogaServiceCount("IOFramebuffer"), yogaServiceCount("IOAccelerator"),
               yogaServiceCount("IOAESAccelerator"), yogaServiceCount("IOEthernetInterface"));
        printf("Yoga panel: manager=%d display=%d watchdog=%d\n",
               yogaServiceCount("AppleDisplayManager"), yogaServiceCount("IODisplay"),
               yogaServiceCount("IOWatchdog"));
        printf("Yoga providers: Adreno=%d IOGPU=%d AppleVirtIOEntropy=%d (-1=no iterator)\n",
               yogaServiceCount("YogaAdrenoPlatform"), yogaServiceCount("IOGPU"),
               yogaServiceCount("AppleVirtIOEntropy"));
    }
    const uint64_t now = xhci_now_us();
    for (unsigned c = 0; c < kClusters; ++c) {
        yogaSampleProgress(current, 10 + 2 * c);
        int peak = -9999;
        unsigned valid = 0, active = 0, fastest = 0, busiest = 0;
        if (sensors[c]) {
            for (unsigned s = 1; s <= 10; ++s) {
                int dc;
                if (!yogaTemperature(readStatus(sensors[c], 0xa0 + 4 * s), dc)) continue;
                ++valid;
                if (dc > peak) peak = dc;
            }
        }
        uint64_t busy = 0;
        for (auto &sample : samples[c]) {
            busy += sample.takeHighLoad();
            unsigned duty = 0;
            const unsigned mhz = sample.recent(now, &duty);
            if (duty > busiest) busiest = duty;
            if (mhz) ++active;
            if (mhz > fastest) fastest = mhz;
        }
        const unsigned n = busy >> 32;
        const unsigned level = channel ? readStatus(channel, 0x118 + c * 8) : UINT32_MAX;
        yogaSampleProgress(current, 11 + 2 * c);
        printf("Yoga CPU%u: level=%u max_active_MHz=%u samples=%u peak_dC=%d sensors=%u duty_pct=%u demand=%d busy_avg_MHz=%u busy_n=%u\n",
               c, level,
               fastest, active, peak, valid, busiest, policy[c].update(busiest, active, valid, peak),
               n ? static_cast<unsigned>(busy) / n : 0, n);
    }
#define YOGA_COUNT(x) static_cast<unsigned long long>(__atomic_load_n(&(x), __ATOMIC_RELAXED))
    yogaSampleProgress(current, 20);
    unsigned timer = 0, ipi = 0;
    for (unsigned i = 0; i < 4 * kClusters; ++i) {
        if (armcpu_core_timer[i]) timer |= 1u << i;
        if (armcpu_core_sgi[i]) ipi |= 1u << i;
    }
    printf("Yoga SMP: up=0x%llx timer=0x%x ipi=0x%x sched=%u\n",
           YOGA_COUNT(ml_cpu_up_processors), timer, ipi, armcpu_cpu_init_completed);
    printf("Yoga IO: root_reads=%llu bytes=%llu read_us=%llu wait_us=%llu errors=%llu data_reads=%llu writes=%llu failures=%llu\n",
           YOGA_COUNT(readCount), YOGA_COUNT(readBytes), YOGA_COUNT(readTime), YOGA_COUNT(readWait),
           YOGA_COUNT(readErrors), YOGA_COUNT(native_data_io_reads), YOGA_COUNT(native_data_io_writes),
           YOGA_COUNT(native_ram_block_failures));
    if (bootReads.took || bootReads.fetched)
        printf("A14 reads: ahead %u of %u parts, %u MB in %llu ms, %u came too late; macOS took %llu MB; the new list has %u\n",
               bootReads.parts, bootReads.listed(), bootReads.fetched >> 8, (unsigned long long)bootReads.took / 1000, bootReads.missed,
               YOGA_COUNT(bootReads.given) >> 8, bootReads.saved);
    printf("Yoga BOT: reads=%llu blocks=%llu ahead=%llu hits=%llu single=%llu full=%llu\n",
           YOGA_COUNT(readCache.commands), YOGA_COUNT(readCache.fetched),
           YOGA_COUNT(readCache.speculative), YOGA_COUNT(readCache.hits),
           YOGA_COUNT(readCache.singles), YOGA_COUNT(readCache.full));
    printf("Yoga READ10: cbw_us=%llu payload_us=%llu csw_us=%llu\n",
           YOGA_COUNT(storage.read_commands), YOGA_COUNT(storage.read_payload), YOGA_COUNT(storage.read_status));
#undef YOGA_COUNT
    ++reports;
    if (reports == 46 || reports % 10 == 0)
        printf("Yoga sampler: report=%llu complete\n", (unsigned long long)reports);
    yogaSampleProgress(current, 0);
}
