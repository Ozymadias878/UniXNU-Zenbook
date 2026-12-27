// SPDX-License-Identifier: BSD-2-Clause-Patent
// The chip's video decoder (Qualcomm "Iris", a VPU 3.0 at 0xaa00000). Stage 1 of 5: a question, once after each start. The decoder runs a
// program of its own, signed for this laptop, that only the secure firmware can start. Two Linux projects for this laptop report that it
// refuses (github.com/sppidy/zenbook-a14-linux docs/iris-wall.md: "-22" for qcvss8380.mbn; alexVinarskis's enable-Iris patch: "does not
// start" with qcvss8380_pa.mbn). So before any driver is written this asks the secure firmware, with each of the two files that Windows has,
// whether it takes the file as the video processor's, and logs the two numbers of each answer. It also logs which images the firmware says
// it starts, the three video clock gates of the main clock controller and what the SMMU holds for the decoder's streams.
// Nothing of the decoder, its clock controller or its power is touched, and nothing is started: never write the decoder's registers
// without the secure firmware's part, the SoC resets (the same notes).
// The files come from a14-video.bin on the drive (A14VideoFiles.h), which tools/deploy-usb-root.ps1 makes.
// A byte on the USB drive counts starts that did not survive this: after two, the next start leaves it alone.
// Boot argument a14-video: 0 off.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <libkern/crc.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "A14VideoFiles.h"

extern "C" {
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
int a14_drive_mark(uint32_t at, int value);                                             // YogaUsbTransport.cpp
bool a14_drive_file(uint32_t at, uint32_t block, uint8_t *to, uint32_t count);          // YogaUsbTransport.cpp
void a14_video_probe(void);
}

// The kernel's __TEXT is nearly full, and this runs once.
#define A14_RARE __attribute__((noinline, cold, minsize))

namespace {

constexpr uint32_t kGcc = 0x00100000, kSmmu = 0x15000000;
constexpr uint32_t kMemory = 0x87700000, kMemoryRoom = 0x700000;    // where the decoder's program runs (Linux hamoa.dtsi, video_mem)
constexpr uint32_t kMarkAt = 32;        // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 1;                 // the mark is kTry << 2 | starts that did not come back
constexpr unsigned kStartAfterMs = 110000;

struct Answer { int64_t error; uint64_t value; };

// A call to the secure firmware, in Qualcomm's calling convention (as A14Audio.cpp). 1: interrupted, go on with the session in x6.
// -12: busy.
struct Secure {
    A14_RARE Answer call(uint32_t function, uint32_t kinds, uint64_t a, uint64_t b) {
        uint64_t first = function, session = 0;
        for (unsigned resumes = 0, busy = 0; resumes < 100000; ++resumes) {
            register uint64_t x0 __asm__("x0") = first, x1 __asm__("x1") = kinds, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = 0, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            if (int64_t(x0) == -12 && busy++ < 20) {
                first = function;
                session = 0;
                IOSleep(30);
                continue;
            }
            if (x0 != 1) return {int64_t(x0), x1};
            first = 1;
            session = x6;
        }
        return {-1000, 0};
    }
};

// Registers that are only read. An access that faults gives all ones.
struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    A14_RARE bool open(uint64_t address, uint32_t bytes) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }
    ~Window() { OSSafeReleaseNULL(map); }
    uint32_t read(uint32_t reg) const {
        uint32_t value = ~0u;
        return yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr) ? value : ~0u;
    }
};

// What the laptop's firmware left: the decoder's clock gates in the main clock controller (bus, crystal, memory), and the SMMU's places for
// the streams around the decoder's.
A14_RARE void look()
{
    Window gcc, smmu;
    if (gcc.open(kGcc, 0x40000)) IOLog("A14 video: clock gates %x %x %x\n", gcc.read(0x32004), gcc.read(0x32030), gcc.read(0x32018));
    if (!smmu.open(kSmmu, 0x1000)) return;
    const uint32_t id0 = smmu.read(0x20), groups = (id0 & 0xff) < 128 ? id0 & 0xff : 128;
    unsigned used = 0, near = 0;
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t match = smmu.read(0x800 + 4 * i);
        used += match >> 31;
        if (!a14::videoStreamNear(match)) continue;
        if (near++ < 8) IOLog("A14 video: stream place %u: match=%x to=%x\n", i, match, smmu.read(0xc00 + 4 * i));
    }
    IOLog("A14 video: stream places %u of %u used, %u near the decoder's\n", used, groups, near);
}

// One file of a14-video.bin, read and checked. Null when the drive did not give it whole.
A14_RARE uint8_t *load(const a14::VideoFiles::File &file)
{
    const uint32_t room = a14::VideoFiles::whole(file.bytes);
    auto *bytes = static_cast<uint8_t *>(IOMallocData(room));
    if (bytes && a14_drive_file(a14::kVideoFileAt, file.at / 4096, bytes, room / 4096) && crc32(0, bytes, file.bytes) == file.crc) return bytes;
    if (bytes) IOFreeData(bytes, room);
    return nullptr;
}

// Asks about one file. True when the secure firmware takes it.
A14_RARE bool ask(a14::VideoAsk<Secure> &asker, const a14::VideoFiles::File &file)
{
    uint8_t *bytes = load(file);
    a14::SignedImage image;
    const bool fits = bytes && image.open(bytes, file.bytes, kMemory, kMemoryRoom);
    IOLog("A14 video: %s: %u bytes, whole=%u fits=%u, %u pieces, headers=%u hashes=%u, runs in %x\n", file.name, file.bytes, unsigned(bytes != nullptr),
          unsigned(fits), fits ? image.count : 0, fits ? image.headBytes : 0, fits ? image.hashBytes : 0, fits ? image.span() : 0);
    bool taken = false;
    if (fits) {
        const uint32_t room = (image.metaBytes() + 4095) & ~4095u;
        // In one piece, where the secure firmware reads it, as for the audio processor's image.
        IOBufferMemoryDescriptor *meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) | IOOptionBits(kIOMapWriteCombineCache), room,
            0xfffffff000ull);
        if (meta && meta->prepare() == kIOReturnSuccess) {
            const bool made = a14::videoMeta(image, static_cast<uint8_t *>(meta->getBytesNoCopy()), room) != 0;
            __asm__ volatile("dsb sy" ::: "memory");
            if (made) {
                const Answer a = asker.accept(meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone));
                taken = !a.error && !a.value;
                IOLog("A14 video: %s: answer=%lld/%llu taken=%u\n", file.name, a.error, a.value, unsigned(taken));
            }
            meta->complete();
        } else IOLog("A14 video: %s: no memory for the question\n", file.name);
        OSSafeReleaseNULL(meta);
    }
    if (bytes) IOFreeData(bytes, a14::VideoFiles::whole(file.bytes));
    return taken;
}

A14_RARE void question()
{
    look();
    Secure secure;
    a14::VideoAsk<Secure> asker(secure);
    const bool says = asker.canSay();
    const uint64_t starts = says ? asker.starts() : 0;
    IOLog("A14 video: secure firmware says which images it starts=%u: %llx, the video processor's (bit 9)=%u\n", unsigned(says), starts,
          unsigned(starts >> asker.kImage & 1));
    auto *page = static_cast<uint8_t *>(IOMallocData(4096));
    a14::VideoFiles files;
    const bool there = page && a14_drive_file(a14::kVideoFileAt, 0, page, 1) && files.open(page);
    if (page) IOFreeData(page, 4096);
    if (!there) {
        IOLog("A14 video: no firmware file on the drive, nothing asked\n");
        return;
    }
    unsigned asked = 0;
    bool taken = false;
    for (; asked < files.count && !taken; ++asked) taken = ask(asker, files.files[asked]);
    IOLog("A14 video: asked about %u of %u files, taken=%u%s%s\n", asked, files.count, unsigned(taken), taken ? ": " : "",
          taken ? files.files[asked - 1].name : "");
}

A14_RARE void begin(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "a14-video");
    IOSleep(kStartAfterMs);
    int mark = -1;
    for (unsigned i = 0; i < 150 && mark < 0; ++i) {
        if (i) IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    const bool go = mark >= 0 && a14_drive_mark(kMarkAt, tries < 2 ? kTry << 2 | (tries + 1) : 0) >= 0 && tries < 2;
    IOLog("A14 video: mark=%d go=%u\n", mark, unsigned(go));
    if (go) {
        question();
        IOSleep(2000);      // the mark is cleared only after the machine has lived through this
        IOLog("A14 video: question ended, mark cleared=%d\n", a14_drive_mark(kMarkAt, 0));
    } else IOLog("A14 video: left alone at this start\n");
    thread_terminate(current_thread());
}

}  // namespace

extern "C" A14_RARE void a14_video_probe(void)
{
    unsigned mode = 1;
    PE_parse_boot_argn("a14-video", &mode, sizeof mode);
    if (!mode) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(begin, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
