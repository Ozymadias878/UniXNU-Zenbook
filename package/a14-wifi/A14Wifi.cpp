// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Zenbook A14's Wi-Fi: a WCN6855 (17cb:1103) on PCIe4. This file powers the chip, brings the PCIe link up and gives the Wi-Fi
// module (package/a14-wifi/module, Linux's ath11k) its registers, DMA memory, interrupts and firmware files. WifiNet.cpp carries its
// frames to en0 and answers macOS's Wi-Fi requests.
// The order of the steps, the DMA arena and the module's worker come from UniXNU-sheng's WifiProbe.cpp. The register facts are Linux
// 7.0's: hamoa.dtsi (pcie4), gcc-x1e80100.c, tcsrcc-x1e80100.c, pcie-qcom.c, phy-qcom-qmp-pcie.c (sm8550 gen3x2 tables, the same
// chip block as sheng's), x1p42100-asus-zenbook-a14.dtsi (pins and supplies).
// Everything here runs on one thread, late, after the desktop's files are in place. Each step is written to the log before it is made.
// Registers of the PCIe blocks are touched only once their power domain and clocks report on: a read of an unclocked block hangs the bus.
// Boot argument wifi: 0 off, 1 stop after a read-only look, otherwise (the default) the whole driver. log-wifi=1 adds the module's detail.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/cpu_data.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kern_control_private.h>
#include <sys/kpi_mbuf.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "../yoga-usb/A14Rpmh.h"
#include "WifiFirmware.h"
#include "WifiPcieTables.h"
#include "nw_abi.h"
#include "nw_control_endpoint.h"

extern "C" uint64_t a14_low_block_base, a14_low_block_size;
extern "C" vm_map_address_t phystokv(uint64_t pa);
extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
extern "C" unsigned nw_wifi_try_flags;
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
extern "C" void sheng_wifi_net_start(const uint8_t mac[6]);
extern "C" void native_wifi_logf(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

extern "C" { uint32_t a14_wifi_settled; }   // 1 Wi-Fi runs, 2 it has given up or is off (A14Bluetooth.cpp)

namespace {

constexpr uint64_t kGcc = 0x100000, kTlmm = 0xf100000, kTcsr = 0x1fd5000, kParf = 0x1c08000, kPhy = 0x1c0e000;
constexpr uint64_t kDbi = 0x7c000000, kAtu = 0x7c001000, kConfig = 0x7c100000, kMemory = 0x7c300000, kMemoryBytes = 0x1d00000;
// GCC
constexpr uint32_t kGdsc = 0x6b004, kPhyGdsc = 0x6c000, kPcieBcr = 0x6b000, kPhyBcr = 0xb301c, kPhyNocsrBcr = 0xb3020;
constexpr uint32_t kAuxRcg = 0x6b080, kRchngRcg = 0x6b064, kPipeMux = 0x6b07c;
struct Vote {uint32_t reg, bits;};
constexpr Vote kVotes[] = {{0x52008, 0x7f}, {0x52000, 1u << 22}, {0x52028, 1u << 22}, {0x52010, 1u << 27}};
// Status registers of the branches that must run before the controller is touched (bit 31: off). The master AXI and pipe branches
// report nothing useful until the PHY runs, as Linux's BRANCH_HALT_SKIP says.
struct Branch {const char *name; uint32_t reg;};
constexpr Branch kBranches[] = {{"aux", 0x6b038}, {"cfg-ahb", 0x6b034}, {"slv-axi", 0x6b01c}, {"slv-q2a", 0x6b018}, {"rchng", 0x6b050},
                                {"noc-ahb", 0x1002c}, {"noc-sf", 0x10014}};
constexpr uint32_t kOff = 1u << 31;
// TLMM pins: the 3.3 V supply, WLAN_EN, PERST#, CLKREQ#, WAKE#
constexpr unsigned kSupply = 214, kWlanEn = 117, kBtEn = 116, kPerst = 146, kClkReq = 147, kWake = 148;
constexpr unsigned kPins[] = {kSupply, kWlanEn, kPerst, kClkReq, kWake};
// PARF and DesignWare core
constexpr uint32_t kParfSysCtrl = 0x0, kParfPmCtrl = 0x20, kParfPhyCtrl = 0x40, kParfMhiClockReset = 0x174, kParfAxiHalt = 0x1a8;
constexpr uint32_t kParfLtssm = 0x1b0, kParfDbiBase = 0x350, kParfDbiBaseHi = 0x354, kParfSlvSpace = 0x358, kParfSlvSpaceHi = 0x35c;
constexpr uint32_t kParfAtuBase = 0x634, kParfAtuBaseHi = 0x638, kParfDeviceType = 0x1000;
constexpr uint32_t kCommand = 0x4, kBusNumbers = 0x18, kLinkControl = 0x80, kLinkControl2 = 0xa0, kPortDebug0 = 0x728, kPortDebug1 = 0x72c;
constexpr uint32_t kMsiAddrLo = 0x820, kMsiAddrHi = 0x824, kMsiEnable0 = 0x828, kMsiMask0 = 0x82c, kMsiStatus0 = 0x830, kMsiSpi = 141;

// ---- registers ----
struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
    bool open(uint64_t base, uint64_t size) {
        if (va) return true;
        IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        va = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    uint32_t read(uint32_t reg) const {return va[reg / 4];}
    void write(uint32_t reg, uint32_t value) const {va[reg / 4] = value;}
    void set(uint32_t reg, uint32_t bits) const {va[reg / 4] |= bits;}
    void clear(uint32_t reg, uint32_t bits) const {va[reg / 4] &= ~bits;}
    bool waitClear(uint32_t reg, uint32_t mask, unsigned tries) const {
        for (; tries && (read(reg) & mask); --tries) IODelay(100);
        return !(read(reg) & mask);
    }
    // The first read of a block, which an emulator or a closed block answers with a fault instead of a value.
    bool answers(uint32_t reg, uint32_t &value) const {
        uint64_t esr = 0;
        return yoga_safe_mmio_rd32(va + reg / 4, &value, &esr);
    }
};
// Mapped for the life of the kernel: the module uses them until the end.
Window gGcc, gTlmm, gParf, gDbi, gAtu, gCfg, gBar;
uint32_t gBarBytes, gPcieCap, gMsiCap;

// The chip's start is tried up to four times with a full power cycle between, each time a little differently. Bits of a try:
// kContextsFirst is lx11.h's NW_TRY_CONTEXTS_FIRST. kFirmware2 and 3 take amss2.bin and amss3.bin, other versions of the main firmware.
constexpr unsigned kContextsFirst = 1, kSlowLink = 2, kHighVoltage = 4, kBluetoothOn = 8, kFirmware2 = 16, kFirmware3 = 32;
constexpr unsigned kTries[] = {0, kFirmware2, kFirmware3, kContextsFirst | kSlowLink | kHighVoltage | kBluetoothOn};
unsigned gTry;

// Says what comes next and gives the USB log time to be written, so that a step that hangs the machine is the log's last line.
void step(const char *what) {
    IOLog("A14 wifi: next: %s\n", what);
    IOSleep(300);
}

// TLMM: pull in bits 0-1 (1 down, 3 up), function in 2-5, drive (mA / 2 - 1) in 6-8, output enable bit 9; bit 1 of the next register drives.
// A pin with bit 11 set can belong to another processor of the chip, and does while bit 12 is clear: then nothing written here reaches it.
void setPin(unsigned pin, uint32_t config, int level) {
    if (gTlmm.read(pin * 0x1000) & (1u << 11)) config |= 1u << 12;
    if (level >= 0) gTlmm.write(pin * 0x1000 + 4, level ? 2u : 0u);
    gTlmm.write(pin * 0x1000, config);
}
void logPins(const char *when) {
    char line[160]; int at = 0;
    for (unsigned pin : kPins)
        at += snprintf(line + at, sizeof line - at, " %u=%x/%x", pin, gTlmm.read(pin * 0x1000), gTlmm.read(pin * 0x1000 + 4));
    IOLog("A14 wifi: pins %s:%s\n", when, line);
}
void logClocks(const char *when) {
    char line[200]; int at = 0;
    for (const Branch &b : kBranches) at += snprintf(line + at, sizeof line - at, " %s=%08x", b.name, gGcc.read(b.reg));
    IOLog("A14 wifi: power %s: gdsc=%08x phy-gdsc=%08x votes=%08x %08x %08x %08x\n", when, gGcc.read(kGdsc), gGcc.read(kPhyGdsc),
          gGcc.read(kVotes[0].reg), gGcc.read(kVotes[1].reg), gGcc.read(kVotes[2].reg), gGcc.read(kVotes[3].reg));
    IOLog("A14 wifi: clocks %s:%s\n", when, line);
}

void linkReport(const char *when) {
    IOLog("A14 wifi: link %s: state=%02x %08x root link=%08x status=%08x errors=%08x %08x, chip status=%08x device=%08x link=%08x\n", when,
          gDbi.read(kPortDebug0) & 0x3f, gDbi.read(kPortDebug1), gDbi.read(kLinkControl), gDbi.read(0x1c), gDbi.read(0x104), gDbi.read(0x110),
          gCfg.read(4), gCfg.read(gPcieCap + 8), gCfg.read(gPcieCap + 16));
}

// ---- the module's DMA memory ----
// One physically contiguous block below 4 GiB, taken at boot. PCIe4 is cache coherent and its addresses are physical ones: the PCIe SMMU
// belongs to the hypervisor and maps everything 1:1. The first page is the address the chip's interrupts are written to.
constexpr unsigned kArenaBlocks = 32768;
struct Arena {
    struct Block {uint32_t off, size; bool used;};
    uint8_t *va; uint64_t pa; size_t bytes; Block *blocks; unsigned count; size_t used, peak; unsigned failures;
} gArena;

// The kernel keeps a block of low memory back at the start (a14-wifi-memory.patch): on this laptop nothing can find one later. A machine
// with low memory in the kernel's page array, like the emulator, has none kept back and is asked for one here.
bool arenaInit() {
    if (a14_low_block_size) {
        gArena.va = reinterpret_cast<uint8_t *>(phystokv(a14_low_block_base));
        gArena.pa = a14_low_block_base;
        gArena.bytes = size_t(a14_low_block_size) - 0x10000;  // the end is for the sound (package/yoga-usb/A14Audio.cpp)
    }
    for (uint32_t bytes = 64u << 20; !gArena.va && bytes >= 32u << 20; bytes -= 16u << 20) {
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            bytes, 0xfffff000ull);
        if (!d) continue;
        IOByteCount length = 0;
        if (d->prepare() == kIOReturnSuccess) {
            const uint64_t pa = d->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
            if (pa && !(pa & 0xfff) && length >= bytes && pa + bytes <= 1ull << 32) {
                gArena.va = static_cast<uint8_t *>(d->getBytesNoCopy()); gArena.pa = pa; gArena.bytes = bytes;
                break;
            }
            d->complete();
        }
        d->release();
    }
    if (gArena.va) gArena.blocks = static_cast<Arena::Block *>(IOMallocData(kArenaBlocks * sizeof(Arena::Block)));
    IOLog("A14 wifi: memory %zu MB at %llx\n", gArena.bytes >> 20, gArena.pa);
    if (!gArena.blocks) return false;
    bzero(gArena.va, gArena.bytes);
    gArena.blocks[0] = {4096, uint32_t(gArena.bytes - 4096), false};
    gArena.count = 1;
    gArena.used = gArena.peak = 4096;
    return true;
}
// Buffers are aligned to their size rounded up to a power of two: the chip's boot loader refuses an image that is only page aligned. A
// request that finds no such place takes a page aligned one, which is enough for everything the firmware is not started from.
void *arenaTake(size_t n, uint32_t align, uint64_t *bus) {
    for (unsigned i = 0; i < gArena.count; ++i) {
        const Arena::Block whole = gArena.blocks[i];
        if (whole.used) continue;
        const uint32_t start = (whole.off + align - 1) & ~(align - 1), pad = start - whole.off;
        if (whole.size < uint64_t(pad) + n) continue;
        const uint32_t tail = whole.size - pad - uint32_t(n);
        const unsigned extra = (pad ? 1u : 0u) + (tail ? 1u : 0u);
        if (gArena.count + extra > kArenaBlocks) continue;
        memmove(&gArena.blocks[i + extra], &gArena.blocks[i], (gArena.count - i) * sizeof(Arena::Block));
        gArena.count += extra;
        if (pad) gArena.blocks[i++] = {whole.off, pad, false};
        gArena.blocks[i] = {start, uint32_t(n), true};
        if (tail) gArena.blocks[i + 1] = {start + uint32_t(n), tail, false};
        gArena.used += n;
        if (gArena.used > gArena.peak) gArena.peak = gArena.used;
        bzero(gArena.va + start, n);
        if (bus) *bus = gArena.pa + start;
        return gArena.va + start;
    }
    return nullptr;
}
void *arenaAlloc(size_t n, uint64_t *bus) {
    if (!n || n > gArena.bytes) return nullptr;
    n = (n + 63) & ~size_t(63);
    uint32_t align = 64;
    if (n >= 4096) {
        n = (n + 4095) & ~size_t(4095);
        for (align = 4096; align < n;) align <<= 1;
    }
    void *p = arenaTake(n, align, bus);
    if (!p && align > 4096) p = arenaTake(n, 4096, bus);
    if (!p && gArena.failures++ < 8)
        IOLog("A14 wifi: no DMA memory for %zu bytes: %zu of %zu used in %u blocks\n", n, gArena.used, gArena.bytes, gArena.count);
    return p;
}
void arenaFree(void *p) {
    uint8_t *at = static_cast<uint8_t *>(p);
    if (!p || at < gArena.va || at >= gArena.va + gArena.bytes) return;
    const uint32_t off = uint32_t(at - gArena.va);
    unsigned low = 0, high = gArena.count;   // the blocks are in address order
    while (low < high) {const unsigned mid = (low + high) / 2; if (gArena.blocks[mid].off < off) low = mid + 1; else high = mid;}
    if (low >= gArena.count || gArena.blocks[low].off != off || !gArena.blocks[low].used) return;
    gArena.used -= gArena.blocks[low].size;
    gArena.blocks[low].used = false;
    auto join = [](unsigned i) {
        gArena.blocks[i].size += gArena.blocks[i + 1].size;
        memmove(&gArena.blocks[i + 1], &gArena.blocks[i + 2], (gArena.count - i - 2) * sizeof(Arena::Block));
        --gArena.count;
    };
    if (low + 1 < gArena.count && !gArena.blocks[low + 1].used) join(low);
    if (low && !gArena.blocks[low - 1].used) join(low - 1);
}

// ---- the module's messages ----
// Addresses of the network and its stations stay out of the log: every aa:bb:cc:dd:ee:ff loses its last five bytes, every a.b.c.d its last three.
bool hex(char c) {return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');}
bool digit(char c) {return c >= '0' && c <= '9';}
void redact(char *s) {
    for (char *p = s; *p; ++p) {
        unsigned n = 0;
        while (n < 17 && p[n] && (n % 3 == 2 ? p[n] == ':' : hex(p[n]))) ++n;
        if (n == 17) {for (unsigned i = 3; i < 17; ++i) if (i % 3 != 2) p[i] = 'x'; p += 16; continue;}
        if (!digit(*p) || (p != s && (digit(p[-1]) || p[-1] == '.'))) continue;
        unsigned dots = 0, end = 0, run = 0;
        for (; digit(p[end]) || p[end] == '.'; ++end) {
            if (digit(p[end])) {if (++run > 3) break; continue;}
            if (!run || !digit(p[end + 1])) break;
            ++dots; run = 0;
        }
        if (dots != 3) continue;
        bool first = true;
        for (unsigned i = 0; i < end; ++i) {if (p[i] == '.') first = false; else if (!first) p[i] = 'x';}
        p += end - 1;
    }
}
unsigned gDetail;
void pLog(int level, const char *text) {
    if (level > 6 && !gDetail) return;
    // A line equal to one of the last sixteen is only counted.
    static uint32_t recent[16], repeats, lines;
    uint32_t h = 2166136261u;
    for (const char *c = text; *c; ++c) h = (h ^ uint8_t(*c)) * 16777619u;
    for (uint32_t r : recent) if (r == h) {++repeats; return;}
    memmove(&recent[1], &recent[0], sizeof recent - sizeof recent[0]);
    recent[0] = h;
    if (++lines > 4000 && level > 3) return;   // the USB log has room for the rest of the system too
    char line[176];
    strlcpy(line, text, sizeof line);
    redact(line);
    size_t n = strlen(line);
    while (n && line[n - 1] == '\n') line[--n] = 0;
    if (repeats) IOLog("A14 wifi: (%u repeated lines)\n", repeats);
    repeats = 0;
    IOLog("A14 wifi: %d %s\n", level, line);
}

// ---- clock, memory and files for the module ----
uint64_t pNowNs() {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns;}
uint64_t pBootNs() {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns;}
uint64_t pNow() {return pNowNs() / 1000000;}
void pBusyDelayUs(unsigned us) {IODelay(us);}
[[noreturn]] void pHalt() {
    IOLog("A14 wifi: the driver stopped itself\n");
    for (;;) IOSleep(1000);
}
void *hAlloc(size_t n) {
    uint8_t *p = static_cast<uint8_t *>(IOMallocData(n + 16));
    if (!p) return nullptr;
    *reinterpret_cast<size_t *>(p) = n + 16;
    return p + 16;
}
void hFree(void *q) {
    if (!q) return;
    uint8_t *p = static_cast<uint8_t *>(q) - 16;
    IOFreeData(p, *reinterpret_cast<size_t *>(p));
}
void pDmaFree(size_t, void *p, uint64_t) {arenaFree(p);}
uint64_t pDmaMap(void *p, size_t, int) {
    uint8_t *at = static_cast<uint8_t *>(p);
    return at < gArena.va || at >= gArena.va + gArena.bytes ? 0 : gArena.pa + uint64_t(at - gArena.va);
}
void pDmaSync(uint64_t, size_t, int) {__asm__ volatile("dmb sy" ::: "memory");}

// An address of the laptop's own for the case that the chip's memory holds none: made from /chosen/unique-chip-id, as en0's is.
bool boardMac(uint8_t m[6]) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t seed = 0;
    if (id && id->getLength() >= sizeof seed) memcpy(&seed, id->getBytesNoCopy(), sizeof seed);
    OSSafeReleaseNULL(chosen);
    if (!seed) return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    for (unsigned i = 0; i < 6; ++i) m[i] = uint8_t(h >> (8 * i));
    m[0] = uint8_t((m[0] & 0xfe) | 0x02);
    return true;
}
// macOS's own record of the Wi-Fi address: its Wi-Fi daemon makes every network's private address from it and gives up a join without it.
void publishMac() {
    uint8_t m[6];
    if (!boardMac(m)) return;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        if (!chosen->getProperty("mac-address-wifi0")) chosen->setProperty("mac-address-wifi0", m, sizeof m);
        chosen->release();
    }
    IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane);
    if (wlan && !wlan->getProperty("local-mac-address")) wlan->setProperty("local-mac-address", m, sizeof m);
    IOLog("A14 wifi: device tree entry %s\n", wlan ? "present" : "missing");
    OSSafeReleaseNULL(wlan);
}
int macFile(const uint8_t **data, size_t *size) {
    static char text[40];
    uint8_t m[6];
    if (!boardMac(m)) return -1;
    *size = size_t(snprintf(text, sizeof text, "address=%02x%02x%02x%02x%02x%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]));
    *data = reinterpret_cast<const uint8_t *>(text);
    return 0;
}
// Each firmware file is read once and kept.
int pFwGet(const char *path, const uint8_t **data, size_t *size) {
    static struct {char name[24]; uint8_t *data; size_t size;} files[8];
    const char *base = path;
    for (const char *c = path; *c; ++c) if (*c == '/') base = c + 1;
    if (!strcmp(base, "wlan_mac.bin")) return macFile(data, size);
    if (!strcmp(base, "amss.bin") && kTries[gTry] & (kFirmware2 | kFirmware3)) base = kTries[gTry] & kFirmware2 ? "amss2.bin" : "amss3.bin";
    for (auto &f : files) {
        if (f.data && strcmp(f.name, base)) continue;
        if (!f.data) {
            uint8_t *read = nullptr; size_t length = 0;
            const int error = sheng_wifi_firmware_read(base, &read, &length);
            if (error) {native_wifi_logf(5, "no firmware file %s (%d)", base, error); return -1;}
            strlcpy(f.name, base, sizeof f.name);
            f.data = read; f.size = length;
            uint64_t sum = 14695981039346656037ull;   // FNV-1a, to compare with the file that was packed
            for (size_t i = 0; i < length; ++i) sum = (sum ^ read[i]) * 1099511628211ull;
            native_wifi_logf(6, "firmware file %s, %zu bytes, sum %016llx", base, length, sum);
        }
        *data = f.data; *size = f.size;
        return 0;
    }
    return -1;
}

// ---- the chip's configuration space, through the address translation unit's region 0 ----
bool findCaps() {
    uint8_t cap = uint8_t(gCfg.read(0x34));
    for (unsigned guard = 0; cap >= 0x40 && guard < 48; ++guard) {
        const uint32_t w = gCfg.read(cap & ~3u);
        if (uint8_t(w) == 0x10) gPcieCap = cap;
        if (uint8_t(w) == 0x05) gMsiCap = cap;
        cap = uint8_t(w >> 8);
    }
    return gPcieCap && gMsiCap;
}
uint32_t cfgOffset(int off) {
    const uint32_t o = uint32_t(off);
    return o & 0x80000000u ? gPcieCap + (o & 0x7fffffffu) : o;
}
int pCfgRead(int off, int size, uint32_t *v) {
    const uint32_t o = cfgOffset(off);
    if (o >= 0x1000) return -1;
    const uint32_t w = gCfg.read(o & ~3u) >> ((o & 3) * 8);
    *v = size == 4 ? w : size == 2 ? w & 0xffff : w & 0xff;
    return 0;
}
int pCfgWrite(int off, int size, uint32_t v) {
    const uint32_t o = cfgOffset(off);
    if (o >= 0x1000) return -1;
    if (size == 4) {gCfg.write(o, v); return 0;}
    const unsigned shift = (o & 3) * 8;
    const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << shift;
    gCfg.write(o & ~3u, (gCfg.read(o & ~3u) & ~mask) | ((v << shift) & mask));
    return 0;
}
int pMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data) {*lo = uint32_t(gArena.pa); *hi = uint32_t(gArena.pa >> 32); *data = 0; return 0;}

// ---- interrupts ----
// The controller's own MSI receiver: a write of the chip to the address in MSI_ADDR is taken by the controller, sets bit <data> of its
// status and raises PCIe4's "msi0" line. The handler clears the status and wakes the worker, which sleeps otherwise.
volatile uint32_t gMsiPending, gMsiCount, gMsiBits, gMsiWake;
volatile bool gMsiAttached;
void wake() {__atomic_store_n(&gMsiWake, 1u, __ATOMIC_RELEASE); thread_wakeup(event_t(&gMsiWake));}
void msiIrq(void *) {
    const uint32_t status = gDbi.read(kMsiStatus0);
    if (status) gDbi.write(kMsiStatus0, status);
    gMsiCount = gMsiCount + 1;
    gMsiBits = gMsiBits | status;
    __atomic_fetch_or(&gMsiPending, status, __ATOMIC_RELEASE);
    // A line with nothing to clear would never stop: turn the receiver off and let the worker poll.
    static uint32_t empty;
    empty = status ? 0 : empty + 1;
    if (empty > 100000) {gDbi.write(kMsiEnable0, 0); gMsiAttached = false;}
    wake();
}
// Again after every start of the controller. The chip's boot loader already sends interrupts, so this comes before the chip's start: until
// then the module would ask the chip's registers every millisecond, which Linux never does while the firmware starts.
int msiAttach() {
    static int attached = 1;
    if (!armcpu_spi_attach || !gDbi.va) return -78;
    gDbi.write(kMsiAddrLo, uint32_t(gArena.pa));
    gDbi.write(kMsiAddrHi, uint32_t(gArena.pa >> 32));
    gDbi.write(kMsiStatus0, 0xffffffffu);
    gDbi.write(kMsiMask0, 0);
    gDbi.write(kMsiEnable0, 0xffffffffu);
    if (attached) attached = armcpu_spi_attach(32 + kMsiSpi, false, msiIrq, nullptr, nullptr, nullptr);
    gMsiAttached = attached == 0;
    return attached;
}
// Sleeps until an interrupt, a frame to send or ms milliseconds pass; returns at once if one came since the last wait.
void msiWait(unsigned ms) {
    if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) return;
    assert_wait_timeout(event_t(&gMsiWake), THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) {clear_wait(current_thread(), THREAD_AWAKENED); return;}
    thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&gMsiWake, 0u, __ATOMIC_RELEASE);
}
void pSleep(unsigned ms) {if (gMsiAttached && ms) msiWait(ms); else IOSleep(ms);}
void pPoll() {
    nw_wifi_irq_mode(gMsiAttached);
    const uint32_t pending = __atomic_exchange_n(&gMsiPending, 0u, __ATOMIC_ACQ_REL);
    if (pending) nw_wifi_irq_pending(pending);
    nw_wifi_poll();
}

// ---- wpa_supplicant's connection to the module: a kernel control socket for one privileged client ----
struct ControlClient {uint64_t session; uint32_t unit;};
kern_ctl_ref gControlRef;
IOLock *gControlLock;
ControlClient *gControlClient;
errno_t controlError(int status) {
    switch (status) {
        case NW_CONTROL_OK: return 0;
        case NW_CONTROL_INVALID: return EINVAL;
        case NW_CONTROL_BUSY: return EWOULDBLOCK;
        case NW_CONTROL_NOT_READY: return ENXIO;
        case NW_CONTROL_AUTH_FAILED: return EACCES;
        case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
        case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
        case NW_CONTROL_NO_MEMORY: return ENOBUFS;
        case NW_CONTROL_NOT_FOUND: return ENOENT;
        case NW_CONTROL_STALE: return ESTALE;
        default: return EIO;
    }
}
errno_t controlConnect(kern_ctl_ref, sockaddr_ctl *address, void **information) {
    auto *owner = static_cast<ControlClient *>(IOMalloc(sizeof(ControlClient)));
    if (!owner) return ENOMEM;
    const int status = nw_wifi_control_attach(&owner->session);
    if (status) {IOFree(owner, sizeof(*owner)); return controlError(status);}
    owner->unit = address->sc_unit;
    IOLockLock(gControlLock); gControlClient = owner; IOLockUnlock(gControlLock);
    *information = owner;
    return 0;
}
errno_t controlDisconnect(kern_ctl_ref, uint32_t, void *information) {
    if (!information) return 0;   // also called after a refused connect
    auto *owner = static_cast<ControlClient *>(information);
    nw_wifi_control_detach(owner->session);
    IOLockLock(gControlLock); if (gControlClient == owner) gControlClient = nullptr; IOLockUnlock(gControlLock);
    IOFree(owner, sizeof(*owner));
    return 0;
}
int controlReadMbuf(void *source, void *destination, size_t length) {return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);}
errno_t controlReceive(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int) {
    const int status = nw_wifi_control_receive(static_cast<ControlClient *>(information)->session, mbuf_pkthdr_len(packet), controlReadMbuf, packet);
    mbuf_freem(packet);
    return controlError(status);
}
void controlReceived(kern_ctl_ref, uint32_t, void *information, int) {nw_wifi_control_writable(static_cast<ControlClient *>(information)->session);}
errno_t controlGetOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length) {
    if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
    if (!length) return EINVAL;
    if (!bytes || *length < sizeof(uint64_t)) {*length = sizeof(uint64_t); return EMSGSIZE;}
    memcpy(bytes, &static_cast<ControlClient *>(information)->session, sizeof(uint64_t));
    *length = sizeof(uint64_t);
    return 0;
}
int controlSend(void *, uint64_t session, const void *bytes, size_t length) {
    IOLockLock(gControlLock);
    const bool active = gControlClient && gControlClient->session == session;
    const uint32_t unit = active ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    if (!active) return NW_CONTROL_SEND_CLOSED;
    const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
    return !result ? NW_CONTROL_SEND_OK : result == ENOBUFS || result == EWOULDBLOCK ? NW_CONTROL_SEND_AGAIN : NW_CONTROL_SEND_CLOSED;
}
int controlStart() {
    const nw_control_transport transport{nullptr, controlSend, [](void *) {wake();}};
    if (gControlRef) return controlError(nw_wifi_control_transport_set(&transport));
    gControlLock = IOLockAlloc();
    if (!gControlLock) return ENOMEM;
    kern_ctl_reg registration{};
    strlcpy(registration.ctl_name, NW_CONTROL_NAME, sizeof registration.ctl_name);
    registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    registration.ctl_sendsize = 256 * 1024; registration.ctl_recvsize = 512 * 1024;
    registration.ctl_connect = controlConnect; registration.ctl_disconnect = controlDisconnect;
    registration.ctl_send = controlReceive; registration.ctl_getopt = controlGetOption; registration.ctl_rcvd = controlReceived;
    const errno_t result = ctl_register(&registration, &gControlRef);
    if (result) return result;
    return controlError(nw_wifi_control_transport_set(&transport));
}

// ---- the worker: starts the module and runs it for good ----
void runModule() {
    static const struct lx_platform platform = {pNow, pSleep, pPoll, pLog, pHalt, hAlloc, hFree, arenaAlloc, pDmaFree, pDmaMap, pDmaSync, pFwGet,
                                                pNowNs, pBootNs, pBusyDelayUs, _disable_preemption, _enable_preemption};
    nw_wifi_set_platform(&platform);
    static struct nw_board board;
    board.bar = const_cast<uint32_t *>(gBar.va); board.bar_len = gBarBytes;
    board.device_id = uint16_t(gCfg.read(0) >> 16); board.msi_cap = uint16_t(gMsiCap); board.irq_base = 1000;
    board.cfg_read = pCfgRead; board.cfg_write = pCfgWrite; board.msi_target = pMsiTarget;
    board.diagnostics = gDetail; board.pci_mrrs = 512;
    nw_wifi_try_flags = kTries[gTry];
    if (const int error = controlStart()) IOLog("A14 wifi: control socket %d\n", error);
    step("start the driver and the chip's firmware");
    const int msi = msiAttach();
    nw_wifi_irq_mode(gMsiAttached);
    IOLog("A14 wifi: interrupt line %d%s\n", msi, msi ? ", polling" : "");
    const int started = nw_wifi_start(&platform, &board);
    IOLog("A14 wifi: driver start %d\n", started);
    IOLog("A14 wifi: %u interrupts, vectors %08x\n", gMsiCount, gMsiBits);
    if (gDbi.va) linkReport(started ? "after the failed start" : "after the start");
    if (started) return;
    bool network = false;
    uint32_t stage = ~0u, lastMsis = 0, lastFrames = 0;
    uint64_t report = pNow() + 10000, slice = pNowNs(), lastCpu = thread_get_runtime_self();
    unsigned reports = 0;
    for (;;) {
        const int busy = nw_wifi_step();
        if (nw_wifi_stats.stage != stage) {
            stage = nw_wifi_stats.stage;
            IOLog("A14 wifi: stage %u, last error %d\n", stage, nw_wifi_stats.last_err);
        }
        if (!network && stage >= 4) {
            network = true;
            __atomic_store_n(&a14_wifi_settled, 1u, __ATOMIC_RELEASE);
            struct nw_wifi_status status; nw_wifi_status_get(&status);
            // macOS's first request asks only for networks already heard, so the first search does not wait for one.
            const int scan = nw_wifi_scan_frequencies(nullptr, 0, nullptr, 0);
            IOLog("A14 wifi: first search %d\n", scan);
            sheng_wifi_net_start(status.mac);
        }
        if (!busy) {
            if (gMsiAttached) {if (const unsigned wait = nw_wifi_wait_ms(1000)) msiWait(wait);}
            else IOSleep(1);
            slice = pNowNs();
        } else if (pNowNs() - slice >= 4000000) {
            thread_yield_to_preemption();
            slice = pNowNs();
        }
        const uint64_t now = pNow();
        if (now < report) continue;
        report = now + (++reports < 12 ? 10000 : 60000);
        const uint64_t cpu = thread_get_runtime_self(); uint64_t cpuNs = 0;
        absolutetime_to_nanoseconds(cpu - lastCpu, &cpuNs);
        nw_control_stats control{}; nw_wifi_control_stats_get(&control);
        IOLog("A14 wifi: stage=%u scans=%u networks=%u beacons=%u frames=+%u interrupts=+%u vectors=%08x cpu-ms=%llu memory=%zu/%zu failures=%u helper=%llu/%llu\n",
              stage, nw_wifi_stats.scans, nw_wifi_stats.bss_seen, nw_wifi_stats.beacons, nw_wifi_stats.frames - lastFrames, gMsiCount - lastMsis, gMsiBits,
              cpuNs / 1000000, gArena.used, gArena.peak, gArena.failures, control.connections, control.disconnections);
        lastCpu = cpu; lastMsis = gMsiCount; lastFrames = nw_wifi_stats.frames;
    }
}

// ---- from power to a chip that answers ----
void atuRegion(unsigned region, uint64_t cpu, uint64_t bytes, uint64_t pci, uint32_t type) {
    const uint32_t r = region * 0x200;
    gAtu.write(r + 0x08, uint32_t(cpu));
    gAtu.write(r + 0x0c, uint32_t(cpu >> 32));
    gAtu.write(r + 0x10, uint32_t(cpu + bytes - 1));
    gAtu.write(r + 0x20, uint32_t((cpu + bytes - 1) >> 32));
    gAtu.write(r + 0x14, uint32_t(pci));
    gAtu.write(r + 0x18, uint32_t(pci >> 32));
    gAtu.write(r + 0x00, type);
    gAtu.write(r + 0x04, 1u << 31);
    for (unsigned i = 0; i < 100 && !(gAtu.read(r + 0x04) & (1u << 31)); ++i) IODelay(10);
}
void pulse(uint32_t bcr) {
    gGcc.set(bcr, 1);
    IODelay(1000);
    gGcc.clear(bcr, 1);
    IODelay(1000);
}
bool powerOn() {
    step("supplies and the chip's enable pin");
    A14Rpmh<Window> rpmh{"A14 wifi"};
    if (!rpmh.open()) {IOLog("A14 wifi: no power controller\n"); return false;}
    rpmh.rail("ldoi3", 880);
    rpmh.rail("ldoe3", 1200);
    rpmh.bus("PC0", 2000000);    // 2 GB/s for the PCIe path
    if (kTries[gTry] & kHighVoltage) rpmh.level("cx.lvl");
    // PERST# low, CLKREQ# and WAKE# as Linux sets them; the chip starts from nothing: enable low first
    setPin(kPerst, 1u << 9, 0);
    setPin(kClkReq, 3u | 1u << 2, -1);
    setPin(kWake, 3u, -1);
    setPin(kWlanEn, 3u << 6 | 1u << 9, 0);
    if (gTry) {setPin(kSupply, 1u << 9, 0); IOSleep(200);}
    setPin(kSupply, 1u << 9, 1);
    IOSleep(150);
    if (kTries[gTry] & kBluetoothOn) setPin(kBtEn, 3u << 6 | 1u << 9, 1);
    setPin(kWlanEn, 3u << 6 | 1u << 9, 1);
    IOSleep(60);
    logPins("with the chip on");

    step("PCIe4 power domains and clocks");
    gGcc.clear(kGdsc, 1);
    gGcc.clear(kPhyGdsc, 1);
    for (unsigned i = 0; i < 200 && !(gGcc.read(kGdsc) & gGcc.read(kPhyGdsc) & (1u << 31)); ++i) IODelay(50);
    if (!(gGcc.read(kGdsc) & gGcc.read(kPhyGdsc) & (1u << 31))) {logClocks("domains stay off"); return false;}
    // Clock sources: aux from the 19.2 MHz crystal, the PHY's rate change clock 100 MHz (GPLL0 even / 3), the pipe clock on the crystal until the PHY runs.
    gGcc.write(kAuxRcg + 4, 0);
    gGcc.set(kAuxRcg, 1);
    gGcc.write(kRchngRcg + 4, 6u << 8 | 5u);
    gGcc.set(kRchngRcg, 1);
    gGcc.waitClear(kAuxRcg, 1, 100);
    gGcc.waitClear(kRchngRcg, 1, 100);
    gGcc.write(kPipeMux, (gGcc.read(kPipeMux) & ~3u) | 2u);
    for (const Vote &v : kVotes) gGcc.set(v.reg, v.bits);
    Window tcsr;
    if (!tcsr.open(kTcsr, 0x1000)) return false;
    const uint32_t reference = tcsr.read(0x100);
    tcsr.write(0x100, reference | 1);
    IODelay(500);
    IOLog("A14 wifi: reference clock %08x->%08x\n", reference, tcsr.read(0x100));
    OSSafeReleaseNULL(tcsr.map);
    logClocks("on");
    for (const Branch &b : kBranches) if (gGcc.read(b.reg) & kOff) {IOLog("A14 wifi: clock %s stays off\n", b.name); return false;}
    pulse(kPcieBcr);
    pulse(kPhyNocsrBcr);
    pulse(kPhyBcr);
    return true;
}
bool linkUp() {
    step("PCIe4 controller registers");
    if (!gParf.open(kParf, 0x3000) || !gDbi.open(kDbi, 0x1000) || !gAtu.open(kAtu, 0x1000)) return false;
    // qcom_pcie_init_2_7_0 after its resets
    gParf.write(kParfDeviceType, 4);
    gParf.clear(kParfPhyCtrl, 1);
    gParf.write(kParfDbiBase, uint32_t(kDbi));
    gParf.write(kParfDbiBaseHi, uint32_t(kDbi >> 32));
    gParf.write(kParfAtuBase, uint32_t(kAtu));
    gParf.write(kParfAtuBaseHi, uint32_t(kAtu >> 32));
    gParf.write(kParfSlvSpace, 0);
    gParf.write(kParfSlvSpaceHi, 0x80000000u);
    gParf.clear(kParfSysCtrl, 1u << 29);
    gParf.set(kParfMhiClockReset, 1u << 4);
    gParf.clear(kParfPmCtrl, 1u << 5);
    gParf.set(kParfAxiHalt, 1u << 31);

    step("PCIe4 PHY");
    Window phy;
    if (!phy.open(kPhy, 0x2000)) return false;
    using namespace wifi_phy;
    phy.set(kPowerDownControl, 3);
    for (const Init &e : kSerdes) phy.write(e.offset, e.value);
    for (const Init &e : kTx) {phy.write(e.offset, e.value); phy.write(e.offset + kTx2, e.value);}
    for (const Init &e : kRx) {phy.write(e.offset, e.value); phy.write(e.offset + kRx2, e.value);}
    for (const Init &e : kPcs) phy.write(e.offset, e.value);
    for (const Init &e : kPcsMisc) phy.write(e.offset, e.value);
    gGcc.clear(kPipeMux, 3);
    phy.clear(kSwReset, 1);
    phy.set(kStartControl, 3);
    IODelay(1000);
    const bool ready = phy.waitClear(kPcsStatus1, 1u << 6, 200);
    IOLog("A14 wifi: PHY %s status=%08x\n", ready ? "ready" : "not ready", phy.read(kPcsStatus1));
    OSSafeReleaseNULL(phy.map);
    if (!ready) return false;

    step("PCIe4 link");
    uint32_t id = 0;
    if (!gDbi.answers(0, id)) {IOLog("A14 wifi: the root port does not answer\n"); return false;}
    gDbi.write(kBusNumbers, 0x00010100);
    gDbi.set(kCommand, 6);
    if (kTries[gTry] & kSlowLink) gDbi.write(kLinkControl2, (gDbi.read(kLinkControl2) & ~0xfu) | 1);   // 2.5 GT/s
    unsigned ms = 1000, tries = 0;
    for (; ms >= 1000 && tries < 3; ++tries) {
        gParf.clear(kParfLtssm, 1u << 8);
        setPin(kPerst, 1u << 9, 0);
        IOSleep(100);
        setPin(kPerst, 1u << 9, 1);
        IODelay(1000);
        gParf.set(kParfLtssm, 1u << 8);
        for (ms = 0; ms < 1000 && !((gDbi.read(kPortDebug1) & (1u << 4)) && (gDbi.read(kPortDebug0) & 0x3f) == 0x11); ++ms) IOSleep(1);
    }
    const uint32_t link = gDbi.read(kLinkControl) >> 16;
    IOLog("A14 wifi: root port %08x link %s after %u ms, try %u: state=%02x %08x speed=gen%u width=x%u\n", id, ms < 1000 ? "up" : "DOWN", ms, tries,
          gDbi.read(kPortDebug0) & 0x3f, gDbi.read(kPortDebug1), link & 0xf, link >> 4 & 0x3f);
    logPins(ms < 1000 ? "with the link up" : "with the link down");
    return ms < 1000;
}
bool openChip() {
    step("the chip's configuration space");
    if (!gCfg.open(kConfig, 0x1000)) return false;
    atuRegion(0, kConfig, 0x100000, 1u << 24, 4);   // type 0 accesses to bus 1, device 0
    uint32_t id = 0;
    if (!gCfg.answers(0, id) || id != 0x110317cb || !findCaps()) {IOLog("A14 wifi: chip %08x is not the WCN6855\n", id); return false;}
    atuRegion(1, kMemory, kMemoryBytes, kMemory, 0);
    gDbi.write(0x20, uint32_t(((kMemory + kMemoryBytes - 1) & 0xfff00000u) | ((kMemory >> 16) & 0xfff0u)));
    gCfg.write(0x10, 0xffffffffu);
    const uint32_t mask = gCfg.read(0x10), size = ~(mask & ~0xfu) + 1;
    if (!(mask & ~0xfu) || size > kMemoryBytes / 2) {IOLog("A14 wifi: BAR mask %08x\n", mask); return false;}
    const uint32_t address = uint32_t((kMemory + size - 1) & ~uint64_t(size - 1));
    gCfg.write(0x10, address);
    if ((mask & 6u) == 4u) gCfg.write(0x14, 0);
    gCfg.write(0x04, (gCfg.read(0x04) & 0xffffu) | 6u);
    // The chip may mark its accesses "no snoop", which would pass by data that is still in the processor's caches. Do not allow that.
    gCfg.write(gPcieCap + 8, gCfg.read(gPcieCap + 8) & 0xffffu & ~(1u << 11));
    IOLog("A14 wifi: chip %08x revision %02x board %08x BAR %08x + %x\n", id, gCfg.read(8) & 0xff, gCfg.read(0x2c), gCfg.read(0x10), size);
    gBarBytes = size < 0x200000 ? size : 0x200000;
    if (!gBar.open(address, gBarBytes)) return false;
    step("the chip's registers");
    uint32_t length = 0;
    if (!gBar.answers(0, length) || length == 0xffffffffu) {IOLog("A14 wifi: the chip's registers do not answer (%08x)\n", length); return false;}
    IOLog("A14 wifi: chip registers: length=%x version=%x status=%x\n", length, gBar.read(8), gBar.read(0x48));
    return true;
}

// wifi=3, for the emulator: the driver starts on plain memory that answers like the chip as far as its version. The chip's firmware never
// runs there, so a good end is a driver that gives up on its own and a system that keeps running.
void selfTest() {
    static const uint32_t config[][2] = {{0x00, 0x110317cb}, {0x04, 0x00100006}, {0x08, 0x02800001}, {0x2c, 0x950a14cd}, {0x34, 0x50},
                                         {0x50, 0x01867005}, {0x70, 0x00020010}, {0x80, 0x10210000}};
    gCfg.va = static_cast<volatile uint32_t *>(IOMallocZeroData(0x1000));
    gBarBytes = 0x200000;
    gBar.va = static_cast<volatile uint32_t *>(IOMallocZeroData(gBarBytes));
    if (!gCfg.va || !gBar.va) return;
    for (const auto &e : config) gCfg.write(e[0], e[1]);
    gBar.write(0x224, 0x210);
    IOLog("A14 wifi: self-test, capabilities %d\n", findCaps());
    // Twice: on the laptop the driver starts again after a failed start.
    runModule();
    gTry = 3;
    runModule();
    IOLog("A14 wifi: self-test ended\n");
}

// Bluetooth is in the same chip and waits for this: a failed start here switches off what both use.
[[noreturn]] void ends() {
    __atomic_store_n(&a14_wifi_settled, 2u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
    __builtin_unreachable();
}

void wifiThread(void *argument, wait_result_t) {
    thread_set_thread_name(current_thread(), "a14-wifi");
    const bool look = uintptr_t(argument) == 1;
    if (uintptr_t(argument) == 3) {
        publishMac();
        if (arenaInit()) selfTest();
        ends();
    }
    publishMac();
    const bool memory = arenaInit();
    // The firmware files come with the Data add-on. The desktop has the machine to itself for a little longer.
    const uint8_t *data = nullptr; size_t size = 0;
    unsigned waited = 0;
    for (; waited < 900; waited += 5) {
        uint8_t *probe = nullptr;
        const int error = sheng_wifi_firmware_read("m3.bin", &probe, &size);
        if (!error) {IOFreeData(probe, size); break;}
        if (error != EAGAIN) {IOLog("A14 wifi: firmware files: error %d, Wi-Fi stays off\n", error); ends();}
        IOSleep(5000);
    }
    if (waited >= 900 || !memory) {IOLog("A14 wifi: %s, Wi-Fi stays off\n", memory ? "no firmware files" : "no memory"); ends();}
    IOSleep(20000);
    uint32_t value = 0;
    if (!gGcc.open(kGcc, 0x100000) || !gTlmm.open(kTlmm, 0x100000) || !gGcc.answers(kGdsc, value) || !gTlmm.answers(kPerst * 0x1000, value)) {
        IOLog("A14 wifi: this machine has no such hardware\n");
        ends();
    }
    IOLog("A14 wifi: found\n");
    logPins("found");
    logClocks("found");
    if (look) ends();
    for (; gTry < sizeof kTries / sizeof *kTries; ++gTry) {
        IOLog("A14 wifi: try %u, way %x\n", gTry + 1, kTries[gTry]);
        if (pFwGet("amss.bin", &data, &size) || !powerOn() || !linkUp() || !openChip()) {IOLog("A14 wifi: not started\n"); continue;}
        runModule();   // comes back only if the start failed
        gCfg.write(4, gCfg.read(4) & 0xffffu & ~4u);
        gDbi.write(kMsiEnable0, 0);     // no interrupt may ask the controller while the next try powers it down
        gMsiAttached = false;
    }
    ends();
}

}  // namespace

unsigned nw_wifi_try_flags;
extern "C" void nw_wifi_memory_clean(void) {if (gArena.va) CleanPoC_DcacheRegion(vm_offset_t(gArena.va), gArena.bytes);}
extern "C" void native_wifi_logf(int level, const char *fmt, ...) {
    char line[176];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pLog(level, line);
}
// The network side: a frame was queued, send it now.
extern "C" void sheng_wifi_wake(void) {wake();}
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {return pFwGet(name, data, size);}
// WifiNet.cpp's stall report asks sheng's kernel tracer; this kernel has none.
extern "C" int boot_kthread_report(const char *, char *, unsigned) {return -1;}
extern "C" unsigned boot_cpu_kick(char *out, unsigned size) {if (size) *out = 0; return 0;}

extern "C" void a14_wifi_probe(void) {
    unsigned mode = 2;
    PE_parse_boot_argn("wifi", &mode, sizeof mode);
    PE_parse_boot_argn("log-wifi", &gDetail, sizeof gDetail);
    if (!mode) {a14_wifi_settled = 2; return;}
    thread_t thread = nullptr;
    if (kernel_thread_start(wifiThread, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
// What WifiNet.cpp and ShengEthernet.cpp ask of sheng's other drivers: the power mode (normal) and AirDrop's radio (there is none).
extern "C" volatile uint32_t sheng_power_mode = 0;
extern "C" void sheng_wifi_awdl_radio_power(int) {}
