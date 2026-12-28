// SPDX-License-Identifier: BSD-2-Clause-Patent
// The chip's video decoder (Qualcomm "Iris", a VPU 3.0 at 0xaa00000). Stage 2 of 5, second part: a test, once after a start, and only
// when kRunsUnasked below, the mark byte's bit 7 or a14-video=2 says so.
// What ran on the laptop so far: the secure firmware takes qcvss8380_pa.mbn (a14-usb-48); with MXC asked for, the clocks and both
// power domains come up, the secure firmware places, starts and stops the program, and all goes off again (a14-usb-50). In those
// 500 ms the SMMU refused nothing: the decoder's own processor waits for the first word from here.
// This part gives that first word. This kernel runs without Qualcomm's hypervisor, which under Windows decides what memory the decoder
// reaches, and Linux has no answer for that yet on this chip (x1-el2.dtso: "TODO: Add video-firmware iommus"). So:
//   - a translation of its own in the SMMU (A14VideoMmu.h): the program's 7 MiB at address 0 and at 0x87700000, and the shared queues
//     at 0x1000000, for stream 0x1940 (Linux: the decoder's stream for everything but pictures);
//   - the queues' table and the registers that tell the program to go on (A14VideoBoot.h), then up to 100 ms for its answer;
//   - if the SMMU refuses an access of another stream between 0x1940 and 0x195f, that stream gets the same translation, the program is
//     stopped and started again, at most four times. So the stream of the decoder's own processor is found, whatever it is;
//   - then the program is stopped, the streams and the translation are taken away, and power and voltage go off as before.
// MMCX and the bus MM1 are the display's and are not asked for. The decoder's WRAPPER_TZ registers (0xaac0000) are never written:
// Linux on this laptop reports that the SoC resets (github.com/sppidy/zenbook-a14-linux docs/iris-wall.md).
// The files come from a14-video.bin on the drive (A14VideoFiles.h), which tools/deploy-usb-root.ps1 makes.
// The mark byte: bit 7 says "run the test"; the bits below count starts that did not survive it, and after one the next start leaves
// it alone. Boot argument a14-video: 0 off, 2 runs it without the mark's bit 7.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <libkern/crc.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include "A14VideoFiles.h"
#include "A14VideoBoot.h"
#include "A14VideoTalk.h"
#include "A14VideoMmu.h"
#include "A14VideoPower.h"
#include "../yoga-usb/A14Rpmh.h"

extern "C" {
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
bool arm_vm_outside_range(unsigned index, uint64_t *from, uint64_t *to);
int a14_drive_mark(uint32_t at, int value);                                             // YogaUsbTransport.cpp
bool a14_mxc_want(bool on);         // A14Camera.cpp
bool a14_drive_file(uint32_t at, uint32_t block, uint8_t *to, uint32_t count);          // YogaUsbTransport.cpp
void a14_video_probe(void);
}

// The kernel's __TEXT is nearly full, and this runs once.
#define A14_RARE __attribute__((noinline, cold, minsize))

namespace {

constexpr uint32_t kGcc = 0x00100000, kSmmu = 0x15000000, kVideoCc = 0x0aaf0000, kVpu = 0x0aa00000;
constexpr uint32_t kMemory = 0x87700000, kMemoryRoom = 0x700000;    // where the decoder's program runs (Linux hamoa.dtsi, video_mem)
constexpr uint32_t kMarkAt = 32;        // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 4;                 // the mark is kTry << 2 | starts that did not come back
constexpr unsigned kStartAfterMs = 110000;
// Whether the test runs without being asked for by the mark's bit 7 or a14-video=2. True while somebody is there to look at the laptop;
// false for a version that has to start unattended.
constexpr bool kRunsUnasked = true;
constexpr uint32_t kAgainSoonMs = 45000, kAgainMs = 300000;

struct Answer { int64_t error; uint64_t value; };

// A call to the secure firmware, in Qualcomm's calling convention (as A14Audio.cpp). 1: interrupted, go on with the session in x6.
// -12: busy.
struct Secure {
    A14_RARE Answer call(uint32_t function, uint32_t kinds, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
        uint64_t first = function, session = 0;
        for (unsigned resumes = 0, busy = 0; resumes < 100000; ++resumes) {
            register uint64_t x0 __asm__("x0") = first, x1 __asm__("x1") = kinds, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = d, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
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

// A block of registers. An access that faults reads as all ones, and a write that faults is dropped.
struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    A14_RARE bool open(uint64_t address, uint32_t bytes, IOOptionBits kind = kIOMapInhibitCache) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
        map = memory ? memory->map(kIOMapAnywhere | kind) : nullptr;
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }
    ~Window() { OSSafeReleaseNULL(map); }
    uint32_t read(uint32_t reg) const {
        uint32_t value = ~0u;
        return yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr) ? value : ~0u;
    }
    void write(uint32_t reg, uint32_t value) const { (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr); }
    void delay(unsigned us) const { IODelay(us); }
};
using Power = a14::VideoPower<Window, Window>;

// A piece of memory that the decoder or the SMMU reads behind this processor's back: written without the cache.
struct Shared {
    IOBufferMemoryDescriptor *memory = nullptr;
    uint8_t *bytes = nullptr;
    A14_RARE bool open(uint32_t room, bool onePiece) {
        memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            IOOptionBits(kIODirectionInOut) | (onePiece ? IOOptionBits(kIOMemoryPhysicallyContiguous) : 0) | IOOptionBits(kIOMapWriteCombineCache),
            room, 0xfffffff000ull);
        if (memory && memory->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(memory);
        bytes = memory ? static_cast<uint8_t *>(memory->getBytesNoCopy()) : nullptr;
        if (bytes) bzero(bytes, room);
        return bytes != nullptr;
    }
    uint64_t at(uint32_t offset) const { return memory->getPhysicalSegment(offset, nullptr, kIOMemoryMapperNone); }
    ~Shared() {
        if (memory) {
            memory->complete();
            memory->release();
        }
    }
};

// The table pages of the translation.
struct Tables {
    static constexpr uint32_t count = 20;
    Shared memory;
    struct Page { uint64_t *words; uint64_t physical; };
    Page page(uint32_t n) const { return {reinterpret_cast<uint64_t *>(memory.bytes + 4096 * n), memory.at(4096 * n)}; }
};

using Power = a14::VideoPower<Window, Window>;
using Mmu = a14::VideoMmu<Window, Tables>;
using Queues = a14::VideoQueues;
// Where the decoder sees the queues. Linux's protected ranges (tz_cp_config_vpu3) end at 0x25800000, and what the program shares
// with this processor has to lie above them: in a14-usb-71v it answered 4, "invalid setting for uc_region", to 0x01000000.
constexpr uint32_t kQueuesAt = a14::kVideoSharedAt;
// The same memory a second time, at the upper end of what Linux gives the decoder (below 0xe0000000): tried in the next round if the
// program answers 4 to the first address as well.
constexpr uint32_t kQueuesAlso = 0xdfc00000;
constexpr uint16_t kStream = 0x1940;

// Lives in test(), so that the kernel has nothing to take down at its end.
struct Video {
    Window gcc, cc, vpu, smmu, program;
    Secure secure;
    Shared meta, queues;
    Tables tables;
    a14::SignedImage image;
    const char *name = "";
    uint8_t *file = nullptr;
    uint32_t fileRoom = 0;
    Mmu *mmu = nullptr;
    ~Video() { if (file) IOFreeData(file, fileRoom); }
};
Video *video;

// What the test found is kept and said again later. The saved log of a start keeps only its first and its last megabyte, and in
// a14-usb-54 the 20 s of this test fell into the hole between them.
char kept[6144];
unsigned keptBytes;

A14_RARE __printflike(1, 2) void say(const char *format, ...)
{
    char line[560];
    va_list list;
    va_start(list, format);
    vsnprintf(line, sizeof line, format, list);
    va_end(list);
    IOLog("A14 video: %s", line);
    const unsigned bytes = unsigned(strlen(line)) + 1;
    if (keptBytes + bytes <= sizeof kept) {
        memcpy(kept + keptBytes, line, bytes);
        keptBytes += bytes;
    }
}

A14_RARE void again(unsigned turn)
{
    for (unsigned at = 0; at < keptBytes; at += unsigned(strlen(kept + at)) + 1) IOLog("A14 video: again %u: %s", turn, kept + at);
}

A14_RARE void next(const char *what)
{
    // The log gets time to reach the USB drive, so that a step that hangs the machine is its last line.
    IOLog("A14 video: next: %s\n", what);
    IOSleep(300);
}

// The memory for the program must be the firmware's to give: none of it may be in what macOS took over as free (as A14Audio.cpp).
A14_RARE bool ours()
{
    uint64_t from, to;
    for (unsigned i = 0; arm_vm_outside_range(i, &from, &to); ++i) {
        if (from < uint64_t(kMemory) + kMemoryRoom && kMemory < to) {
            say("macOS uses %llx to %llx, not started\n", from, to);
            return false;
        }
    }
    return true;
}

// The first file of a14-video.bin that is whole and fits, read into memory that is kept. Sets video->image.
A14_RARE bool load(const a14::VideoFiles &files)
{
    for (uint32_t i = 0; i < files.count; ++i) {
        const a14::VideoFiles::File &file = files.files[i];
        const uint32_t room = a14::VideoFiles::whole(file.bytes);
        auto *bytes = static_cast<uint8_t *>(IOMallocData(room));
        const bool whole = bytes && a14_drive_file(a14::kVideoFileAt, file.at / 4096, bytes, room / 4096) && crc32(0, bytes, file.bytes) == file.crc;
        const bool fits = whole && video->image.open(bytes, file.bytes, kMemory, kMemoryRoom) &&
                          video->meta.open((video->image.metaBytes() + 4095) & ~4095u, true);
        say("%s: whole=%u fits=%u\n", file.name, unsigned(whole), unsigned(fits));
        if (fits) {
            (void)a14::videoMeta(video->image, video->meta.bytes, (video->image.metaBytes() + 4095) & ~4095u);
            video->name = file.name;
            video->file = bytes;
            video->fileRoom = room;
            return true;
        }
        if (bytes) IOFreeData(bytes, room);
    }
    return false;
}

// The secure firmware takes the headers, guards the memory, and starts the program after it was copied there (as in a14-usb-50).
A14_RARE bool start(a14::VideoAsk<Secure> &asker)
{
    const a14::SignedImage &image = video->image;
    __asm__ volatile("dsb sy" ::: "memory");
    const Answer taken = asker.accept(video->meta.at(0));
    const bool good = !taken.error && !taken.value;
    const Answer placed = good && image.movable ? asker.place(kMemory, image.span()) : Answer{};
    Answer started = {-1, 0};
    if (good && !placed.error && !placed.value) {
        auto *to = reinterpret_cast<uint8_t *>(video->program.map->getVirtualAddress());
        bzero(to, kMemoryRoom);         // Linux clears all of it
        for (uint32_t i = 0; i < image.count; ++i) {
            if (!image.loads(i)) continue;
            const auto piece = image.piece(i);
            memcpy(to + piece.at, image.file + piece.from, piece.bytes);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        started = asker.start();
    }
    const bool runs = good && !started.error && !started.value;
    if (!runs)
        say("not started: headers=%lld/%llu memory=%lld/%llu start=%lld/%llu\n", taken.error, taken.value, placed.error, placed.value,
              started.error, started.value);
    return runs;
}

// The translation: tables, a free bank, the program's memory and the queues, switched on, and the decoder's known stream through it.
A14_RARE bool translate(Mmu &mmu)
{
    if (!video->tables.memory.open(4096 * Tables::count, true) || !video->queues.open(Queues::kRegion, false)) return false;
    int made = mmu.map(0, kMemory, kMemoryRoom);
    if (!made) made = mmu.map(kMemory, kMemory, kMemoryRoom);
    for (uint32_t done = 0; !made && done < Queues::kRegion; done += 4096) made = mmu.map(kQueuesAt + done, video->queues.at(done), 4096);
    for (uint32_t done = 0; !made && done < Queues::kRegion; done += 4096) made = mmu.map(kQueuesAlso + done, video->queues.at(done), 4096);
    __asm__ volatile("dsb sy" ::: "memory");
    int on = a14::kMmuNoBank, picked = -1;
    uint32_t below = ~0u;
    for (unsigned i = 0; !made && on != a14::kMmuDone && i < 3; ++i) {
        picked = mmu.pick(below);
        if (picked != a14::kMmuDone) break;
        on = mmu.enable();
        below = mmu.bank;
    }
    const int routed = on == a14::kMmuDone ? mmu.route(kStream) : -1;
    say("translation: tables=%d (%u pages) bank=%u picked=%d on=%d stream %x=%d, bank found=%x kept=%x, banks on=%u, 71/40/5 read %x/%x/%x\n",
        made, mmu.used, mmu.bank, picked, on, kStream, routed, mmu.found, mmu.kept, mmu.busy, video->smmu.read((128 + 71) << 12),
        video->smmu.read((128 + 40) << 12), video->smmu.read((128 + 5) << 12));
    say("translation: read back tables=%x/%x attributes=%x sizes=%x/%x kind=%x own=%x\n", mmu.back[0], mmu.back[1], mmu.back[2], mmu.back[3],
        mmu.back[4], mmu.back[5], mmu.back[6]);
    return routed == a14::kMmuDone;
}

// What the program left behind in words: its last-word note, the start of its debug queue, and the registers that say how it is.
A14_RARE void told(unsigned round)
{
    char note[49], debug[49];
    const uint8_t *from[2] = {video->queues.bytes + Queues::kBytes + 4, video->queues.bytes + Queues::kTable + 2 * Queues::kQueueBytes};
    char *to[2] = {note, debug};
    for (unsigned t = 0; t < 2; ++t) {
        for (unsigned i = 0; i < 48; ++i) to[t][i] = from[t][i] >= ' ' && from[t][i] < 127 ? char(from[t][i]) : '.';
        to[t][48] = 0;
    }
    const Mmu::Refusal late = video->mmu ? video->mmu->refused() : Mmu::Refusal{0, 0, 0};
    say("round %u: status=%x interrupts=%x, later translation refused=%x kind=%x address=%llx, note \"%s\", debug \"%s\"\n", round,
        video->vpu.read(0xa004c), video->vpu.read(0xb000c), late.status, late.kind, late.address, note, debug);
}

// The program said "ready": the first two messages to it, and what it says to them.
A14_RARE void talk()
{
    using Talk = a14::VideoTalk;
    static uint8_t message[Talk::kMost];
    next("the first message to the program");
    Talk::Heard heard;
    const int started = a14::videoSay(video->vpu, video->queues.bytes, message, Talk::start(message), heard, 500);
    const int asked = started > 0 && heard.started ? a14::videoSay(video->vpu, video->queues.bytes, message, Talk::version(message), heard, 500) : -3;
    say("talk: start=%d (answers; -1 not sent, -2 unreadable) started=%u refused=%u error=%x other=%x, version=%d \"%s\", written=%u/%u/%u "
        "note=%x\n", started, heard.started, heard.refused, heard.error, heard.other, asked, heard.version, Queues::written(video->queues.bytes, 0),
        Queues::written(video->queues.bytes, 1), Queues::written(video->queues.bytes, 2), Queues::get(video->queues.bytes + Queues::kBytes + 4));
}

A14_RARE void test()
{
    Video all;
    video = &all;
    if (!video->gcc.open(kGcc, 0x40000) || !video->cc.open(kVideoCc, 0x10000) || !video->vpu.open(kVpu, 0xf0000) || !video->smmu.open(kSmmu, 0x100000) ||
        !video->program.open(kMemory, kMemoryRoom, kIOMapWriteCombineCache) || video->gcc.read(Power::GccAhb) == ~0u || !ours()) {
        say("this machine has no such hardware\n");
        return;
    }
    auto *page = static_cast<uint8_t *>(IOMallocData(4096));
    a14::VideoFiles files;
    const bool there = page && a14_drive_file(a14::kVideoFileAt, 0, page, 1) && files.open(page);
    if (page) IOFreeData(page, 4096);
    if (!there || !load(files)) {
        say("no firmware file on the drive, nothing done\n");
        return;
    }
    const Power power{video->gcc, video->cc};
    Mmu mmu{video->smmu, video->tables};
    video->mmu = &mmu;
    // As in a14-usb-50: MXC at its low level was enough. A vote replaces this processor's earlier one, so the camera and this ask in one
    // place (A14Camera.cpp), which keeps the voltage while either wants it.
    next("the decoder's voltage (MXC, low), clocks and power domains");
    const bool asked = a14_mxc_want(true);
    IOSleep(20);
    const int step = asked ? power.on() : -1;
    say("power on failed at step=%d (0: none) asked=%u\n", step, unsigned(asked));
    if (!step) {
        next("the translation in the SMMU");
        const a14::SmmuRefusal before = a14::smmuRefusal(video->smmu);
        if (before.any()) video->smmu.write(0x48, before.status);       // so that only new ones are seen
        if (translate(mmu)) {
            a14::VideoAsk<Secure> asker(video->secure);
            bool ready = false, more = true;
            uint32_t queuesAt = kQueuesAt;
            for (unsigned round = 0; round < 4 && more && !ready; ++round) {
                next("the program is started and told to go on");
                more = false;
                bzero(video->queues.bytes, Queues::kAll);
                Queues::make(video->queues.bytes, queuesAt);
                __asm__ volatile("dsb sy" ::: "memory");
                if (!start(asker)) break;
                IOSleep(20);
                const uint32_t status = a14::videoBoot(video->vpu, queuesAt);
                ready = a14::videoReady(status);
                IOSleep(50);
                const a14::SmmuRefusal r = a14::smmuRefusal(video->smmu);
                const Mmu::Refusal mine = mmu.refused();
                say("round %u: answer=%x ready=%u, SMMU refused=%x kind=%x stream=%x address=%llx, translation refused=%x kind=%x "
                      "address=%llx, written=%u/%u/%u note=%x\n", round, status, unsigned(ready), r.status, r.kind, r.who(), r.address, mine.status,
                      mine.kind, mine.address, Queues::written(video->queues.bytes, 0), Queues::written(video->queues.bytes, 1),
                      Queues::written(video->queues.bytes, 2), Queues::get(video->queues.bytes + Queues::kBytes + 4));
                if (r.any()) video->smmu.write(0x48, r.status);
                if (ready) talk();
                told(round);
                const Answer stop = asker.stop();
                // A stream near the decoder's that had no way through gets the same translation, and the program another start.
                const int routed = r.any() && !ready && a14::videoStreamNear(1u << 31 | r.who()) ? mmu.route(r.who()) : -1;
                more = routed == a14::kMmuDone;
                say("round %u: queues at %x, stopped=%lld/%llu, stream %x through=%d\n", round, queuesAt, stop.error, stop.value, r.who(), routed);
                // "Invalid setting for uc_region" once more: the other address.
                if (!ready && (status & 0xfe) == 4 && queuesAt == kQueuesAt) {
                    queuesAt = kQueuesAlso;
                    more = true;
                }
            }
            say("%s ready=%u streams=%u\n", video->name, unsigned(ready), mmu.streams);
        }
        mmu.off();
    }
    if (step >= 0) {
        next("the decoder's power and voltage, off");
        const unsigned down = power.off();
        say("off, domains down=%u (3: both)\n", down);
        (void)a14_mxc_want(false);
    }
}

A14_RARE void begin(void *force, wait_result_t)
{
    thread_set_thread_name(current_thread(), "a14-video");
    IOSleep(kStartAfterMs);
    int mark = -1;
    for (unsigned i = 0; i < 150 && mark < 0; ++i) {
        if (i) IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    // Bit 7 asks for the test (tools/deploy-usb-root.ps1 writes 0). Bits 2 to 6: which test the count below is for.
    const int armed = mark >= 0 ? mark & 0x80 : 0, tries = mark >= 0 && (mark >> 2 & 0x1f) == kTry ? mark & 3 : 0;
    const bool wanted = kRunsUnasked || armed || force != nullptr;
    const bool go = mark >= 0 && wanted && tries < 1 && a14_drive_mark(kMarkAt, armed | kTry << 2 | (tries + 1)) >= 0;
    say("mark=%d wanted=%u go=%u\n", mark, unsigned(wanted), unsigned(go));
    if (go) {
        test();
        IOSleep(2000);      // the count is cleared only after the machine has lived through this
        say("test ended, mark cleared=%d\n", a14_drive_mark(kMarkAt, armed));
    } else {
        say("left alone at this start\n");
        thread_terminate(current_thread());
    }
    // Twice soon, then every 5 minutes, so that the last megabyte of a start of any length has it once.
    for (unsigned turn = 1;; ++turn) {
        IOSleep(turn < 3 ? kAgainSoonMs : kAgainMs);
        again(turn);
    }
}

}  // namespace

extern "C" A14_RARE void a14_video_probe(void)
{
    unsigned mode = 1;
    PE_parse_boot_argn("a14-video", &mode, sizeof mode);
    if (!mode) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(begin, mode == 2 ? &video : nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
