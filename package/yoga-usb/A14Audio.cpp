// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sound: the audio processor. The speakers hang on two amplifiers that only its clocks and power reach, so everything starts with it. No
// audio register is touched before the processor says that their clocks are on: they stop the machine while those are off.
// a14_audio_probe (boot argument a14-audio: 1 on, 0 off) looks at the memory the processors share, and logs it. It changes nothing.
// a14_adsp_start replaces the small image that the laptop's firmware runs there, which has no sound part, with the full one. That
// processor also looks after the USB-C ports, so a drive on one of them goes away and comes back.
// Then talk opens the message link to its sound part and asks for its state, for power and for clocks (A14SoundLink.h). After
// that, Player passes macOS's sound on to the speakers or headphones whenever there is some, and Recorder what the microphones hear to macOS while an
// app records.
// The same link has a second channel, to the part that looks after the battery (A14Battery.h, A14BatteryService.cpp).
// The numbers are from Linux's hamoa.dtsi and qcom_q6v5_pas.c (x1e80100_adsp_resource).
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <libkern/crc.h>
#include "A14Adsp.h"
#include "A14Battery.h"
#include "A14PortTalk.h"
#include "A14PdChip.h"
#include "A14ChargeLog.h"
#include "A14HdmiSound.h"
#include "A14Headphones.h"
#include "A14Rpmh.h"
#include "A14Smem.h"
#include "A14Smmu.h"
#include "A14SoundLink.h"
#include "A14SoundPlayer.h"
#include "A14SoundRecorder.h"

#define A14_RARE __attribute__((noinline, cold, minsize))

// The runs of low memory that macOS took over (patches/xnu, arm_vm_init.c).
extern "C" bool arm_vm_outside_range(unsigned int index, uint64_t *base, uint64_t *end);
// The block of low memory that the kernel keeps back (patches/xnu/a14-wifi-memory.patch). Wi-Fi leaves its end to the sound.
extern "C" uint64_t a14_low_block_base, a14_low_block_size;
extern "C" vm_map_address_t phystokv(uint64_t pa);
extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
extern "C" bool yoga_safe_mmio_rd32(const volatile uint32_t *addr, uint32_t *out, uint64_t *fault_esr);
extern "C" bool yoga_safe_mmio_wr32(volatile uint32_t *addr, uint32_t val, uint64_t *fault_esr);
extern "C" bool a14_sound_publish(void);  // A14SoundService.cpp
extern "C" void a14_sound_news(void);
extern "C" bool a14_battery_wanted(void);  // A14BatteryService.cpp
extern "C" bool a14_battery_ports(void);
extern "C" { uint32_t a14_ports_video; }  // a screen on the second USB-C port, for A14Hdmi.cpp (A14PortTalk.h, `screen`)
extern "C" uint32_t a14_ports_dock;       // A14Ports.cpp: a USB device is on the second USB-C port
extern "C" void a14_battery_took(const a14::BatteryReading *reading, const char *model);
extern "C" volatile uint64_t a14_asleep_ticks;  // YogaUsbTransport.cpp: grows with every sleep
extern "C" bool a14_sound_mark(bool on) __attribute__((weak));  // YogaUsbTransport.cpp: leaves sound out at the next start

namespace {
constexpr uint32_t kShared = 0xffe00000, kSharedBytes = 0x200000;
constexpr uint16_t kApps = 0, kAdsp = 2, kEverybody = 0xfffe;
constexpr uint16_t kStatesIn = 443, kStatesOut = 429, kCrash = 423;

struct Shared {
    volatile uint32_t *base = nullptr;
    uint32_t read(uint32_t offset) const { return base[offset / 4]; }
};

struct Answer { int64_t error; uint64_t value; };

// A call to the secure firmware, in Qualcomm's calling convention. 1: interrupted, go on with the session in x6. -12: busy.
A14_RARE Answer call(uint32_t function, uint32_t kinds, uint64_t a, uint64_t b = 0, uint64_t c = 0)
{
    uint64_t first = function, session = 0;
    for (unsigned resumes = 0, busy = 0; resumes < 100000; ++resumes) {
        register uint64_t x0 __asm__("x0") = first, x1 __asm__("x1") = kinds, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                          x4 __asm__("x4") = c, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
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

A14_RARE void look(void *, wait_result_t)
{
    IOSleep(20000);
    IODeviceMemory *range = IODeviceMemory::withRange(kShared, kSharedBytes);
    IOMemoryMap *map = range ? range->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    OSSafeReleaseNULL(range);
    if (map) {
        const Shared shared = {reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress())};
        a14::Smem<Shared> memory(shared, kSharedBytes);
        int problem = memory.open(kApps, kAdsp);
        IOLog("A14 audio: shared memory problem=%d\n", problem);
        if (!problem) {
            unsigned lines = 0;
            problem = memory.items([&](const a14::Smem<Shared>::Item &item) {
                if (lines++ < 48) IOLog("A14 audio: item %u, %u bytes at %x\n", item.id, item.bytes, item.offset);
            });
            const auto show = [](const char *name, uint32_t value) { IOLog("A14 audio:   %s=%x\n", name, value); };
            const int in = memory.states(memory.find(kStatesIn), show), out = memory.states(memory.find(kStatesOut), show);
            // slave-kernel: 1 crashed, 2 ready, 4 has its own power votes, 8 stopped.
            IOLog("A14 audio: items=%u problem=%d, states from the audio processor=%d, to it=%d\n", lines, problem, in, out);
        }
        if (memory.open(kEverybody, kEverybody) == 0) {
            const auto crash = memory.find(kCrash);
            char text[81] = {};
            for (uint32_t i = 0; crash.offset && i < sizeof text - 1 && i + 4 <= crash.bytes; ++i) {
                const char c = char(shared.read(crash.offset + (i & ~3u)) >> 8 * (i % 4));
                if (!c) break;
                text[i] = c >= 32 && c < 127 ? c : '.';
            }
            IOLog("A14 audio: crash item %u bytes: %s\n", crash.bytes, text);
        }
        map->release();
    }
    thread_terminate(current_thread());
}

// ---- the start of the full image ----
constexpr uint32_t kTree = 0x8b800000, kTreeRoom = 0x80000, kProgram = 0x87e00000, kProgramRoom = 0x3a00000;
constexpr uint32_t kTreeImage = 36, kProgramImage = 1, kSmallTreeImage = 41, kSmallImage = 31;
constexpr uint32_t kInit = 0x42000201, kPlace = 0x42000202, kStart = 0x42000205, kStop = 0x42000206;
constexpr uint16_t kLinkState = 478, kLinkOut = 479, kLinkIn = 480;

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    bool open(uint64_t address, uint32_t bytes, IOOptionBits kind = kIOMapInhibitCache) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, bytes);
        map = memory ? memory->map(kIOMapAnywhere | kind) : nullptr;
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return base != nullptr;
    }
    ~Window() { OSSafeReleaseNULL(map); }
    uint32_t read(uint32_t reg) const { return base[reg / 4]; }
    void write(uint32_t reg, uint32_t value) const { base[reg / 4] = value; __asm__ volatile("dsb sy" ::: "memory"); }
};

struct SharedWrites {
    Window &map;
    uint32_t read(uint32_t offset) const { return map.read(offset); }
    void write(uint32_t offset, uint32_t value) const { map.write(offset, value); }
};

struct Mailbox {
    Window ram, bells;
    uint32_t read(uint32_t at) const { return ram.read(4 * at); }
    void write(uint32_t at, uint32_t value) const { ram.write(4 * at, value); }
    void ring() const { bells.write(0xc, 0); }  // client 0, the always-on processor, signal 0
    void wait() const { IOSleep(1); }
};

// The memory for the image must be the firmware's to give: none of it may be in what macOS took over as free.
A14_RARE bool ours(uint64_t base, uint64_t room)
{
    uint64_t from, to;
    for (unsigned i = 0; arm_vm_outside_range(i, &from, &to); ++i) {
        if (from < base + room && base < to) {
            IOLog("A14 audio: macOS uses %llx to %llx, not started\n", from, to);
            return false;
        }
    }
    return true;
}

// Gives the secure firmware the image's headers and hashes, then puts the image where it runs.
A14_RARE bool place(const a14::SignedImage &image, uint32_t number, uint32_t base, uint32_t room, IOBufferMemoryDescriptor *&meta)
{
    meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) | IOOptionBits(kIOMapWriteCombineCache),
        (image.metaBytes() + 4095) & ~4095u, 0xfffffff000ull);
    if (!meta || meta->prepare() != kIOReturnSuccess) return false;
    auto *bytes = static_cast<uint8_t *>(meta->getBytesNoCopy());
    memcpy(bytes, image.file, image.headBytes);
    memcpy(bytes + image.headBytes, image.file + image.hashFrom, image.hashBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    const Answer init = call(kInit, 2 | 2 << 6, number, meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone));
    const Answer set = init.error || init.value || !image.movable ? Answer{} : call(kPlace, 3, number, base, image.span());
    Window memory;
    const bool good = !init.error && !init.value && !set.error && !set.value && memory.open(base, room, kIOMapWriteCombineCache);
    if (good) {
        auto *to = reinterpret_cast<uint8_t *>(memory.map->getVirtualAddress());
        for (uint32_t i = 0; i < image.count; ++i) {
            if (!image.loads(i)) continue;
            const auto piece = image.piece(i);
            memcpy(to + piece.at, image.file + piece.from, piece.bytes);
            bzero(to + piece.at + piece.bytes, piece.room - piece.bytes);
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    IOLog("A14 audio: image %u headers=%lld/%llu memory=%lld/%llu placed=%u\n", number, init.error, init.value, set.error, set.value,
          unsigned(good));
    return good;
}

A14_RARE bool start(uint32_t number)
{
    const Answer a = call(kStart, 1, number);
    IOLog("A14 audio: image %u started=%lld/%llu\n", number, a.error, a.value);
    return !a.error && !a.value;
}
// ---- the speakers ----
struct SpeakerRegisters {
    Window windows[a14::kSoundBlocks];
    bool open() {
        for (uint32_t i = 0; i < a14::kSoundBlocks; ++i)
            if (!windows[i].open(a14::kSoundBlockAt[i], a14::kSoundBlockBytes[i])) return false;
        return true;
    }
    // A block without its clock answers with an error, which would stop macOS. It is left alone from then on, and reads as 0.
    mutable uint32_t dead = 0;  // a bit for each
    A14_RARE void lose(uint32_t block, uint32_t reg, uint64_t esr) const {
        dead |= 1u << block;
        IOLog("A14 audio: NO ANSWER from block %u (%x) at %x, esr=%llx\n", block, a14::kSoundBlockAt[block], reg, esr);
    }
    uint32_t read(uint32_t block, uint32_t reg) const {
        uint32_t value = 0;
        uint64_t esr = 0;
        if (dead >> block & 1) return 0;
        if (yoga_safe_mmio_rd32(windows[block].base + reg / 4, &value, &esr)) return value;
        lose(block, reg, esr);
        return 0;
    }
    void write(uint32_t block, uint32_t reg, uint32_t value) const {
        uint64_t esr = 0;
        if (!(dead >> block & 1) && !yoga_safe_mmio_wr32(windows[block].base + reg / 4, value, &esr)) lose(block, reg, esr);
    }
    void clean(const void *at, uint32_t bytes) const { CleanPoC_DcacheRegion(vm_offset_t(at), bytes); }
    // Writes back and forgets, so that the next look comes from memory.
    void flush(const void *at, uint32_t bytes) const {
        for (uintptr_t line = uintptr_t(at) & ~uintptr_t(63); line < uintptr_t(at) + bytes; line += 64)
            __asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    template<class... T> void say(const char *format, T... values) const { IOLog(format, values...); }
    void sleepUs(uint32_t us) const { if (us < 1000) IODelay(us); else IOSleep((us + 999) / 1000); }
};

constexpr uint32_t kPlayerMs = 10000;  // after the link; the audio server comes later
using Player = a14::SoundPlayer<SpeakerRegisters>;
using Recorder = a14::SoundRecorder<SpeakerRegisters>;
using Jack = a14::Headphones<SpeakerRegisters>;
Player *player;      // all stay
Recorder *recorder;
Jack *jack;
using Screen = a14::HdmiSound<SpeakerRegisters>;
Screen *screen;
// From A14Hdmi.cpp, which may come first. named: such a screen is there; offered: and its link is up.
struct { bool (*lanes)(bool); char name[16]; uint32_t named, offered; } hdmi;
constexpr uint32_t kMacRecords = 1, kTestRecords = 2, kTestMs = 1500;  // who wants the microphones; the test only logs how loud it is

// The audio processor's way to our memory.
A14_RARE bool openMemory()
{
    Window smmu;
    if (!smmu.open(0x15000000, 0x100000)) return false;
    bool good = true;
    constexpr uint16_t streams[] = {0x1001, 0x1081, 0x1061};
    for (const uint32_t stream : streams) {
        const int answer = a14::smmuLetThrough(smmu, stream);
        IOLog("A14 audio: stream %x at the SMMU=%d\n", stream, answer);
        good &= answer <= a14::kSmmuThere;
    }
    return good;
}

// ---- the message link to its sound part ----
struct SoundLink {
    static constexpr uint32_t kIntent = 512, kIntents = 20;
    QcomGlink glink;
    a14::SoundTalk sound;
    uint32_t ms, shown;
    uint8_t room[kIntent * kIntents];
    // The battery's channel. Its longest answer has 740 bytes.
    static constexpr uint32_t kBatteryIntent = 1024, kBatteryIntents = 16;
    a14::BatteryTalk battery;
    uint32_t batteryShown, batteryBeat, rareShown, linesShown;
    bool chipsNow;
    bool batteryWoke;
    a14::PortTalk ports;                    // the USB-C ports, on the same channel
    uint32_t portWords[a14::PortTalk::kMostBytes / 4], portBytes;
    uint8_t batteryRoom[kBatteryIntent * kBatteryIntents];
    // The charging part's own log.
    static constexpr uint32_t kLogIntent = a14::ChargeLog::kMostBytes + 52, kLogIntents = 2;
    a14::ChargeLog chargeLog;
    uint8_t logRoom[kLogIntent * kLogIntents];
};

A14_RARE void logIs(void *context, QcomGlinkChannel *, int up)
{
    if (up) static_cast<SoundLink *>(context)->chargeLog.restart();
    IOLog("A14 charge log: link up=%d at %u ms\n", up, static_cast<SoundLink *>(context)->ms);
}

A14_RARE void logGot(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *link = static_cast<SoundLink *>(context);
    link->chargeLog.answer(data, length, [](const char *line) { IOLog("A14 charge log: %s\n", line); });
    if (link->chargeLog.answers + link->chargeLog.odd == 1) IOLog("A14 charge log: first answer has %u bytes at %u ms\n", length, link->ms);
}

A14_RARE void batteryIs(void *context, QcomGlinkChannel *, int up)
{
    auto *link = static_cast<SoundLink *>(context);
    if (up) {
        link->battery.restart();
        link->ports.restart();
        link->portBytes = 0;
    }
    IOLog("A14 battery: link up=%d at %u ms\n", up, link->ms);
}

A14_RARE void batteryGot(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *link = static_cast<SoundLink *>(context);
    a14::BatteryTalk &battery = link->battery;
    const bool fresh = battery.answer(link->ms, data, length);
    // The first messages as they come, without the texts behind them: one is the battery's serial number.
    uint32_t owner = 0;
    if (length >= 12) memcpy(&owner, data, 4);
    const bool rare = owner != a14::BatteryTalk::kOwner && owner != a14::PortTalk::kOwner && link->rareShown++ < 40;
    // What each USB-C port's lines are for, whenever that changes: with a screen or a dock it says which pins the picture has to go to.
    const bool lines = link->ports.differs(data, length) && link->linesShown++ < 100;
    if (link->batteryShown++ < 12 || rare || lines) {
        uint32_t w[11] = {};
        memcpy(w, data, length < sizeof w ? length : sizeof w);
        IOLog("A14 battery: at %u ms %u bytes from %u: %x %x, %x %x %x %x %x %x %x %x\n", link->ms, length, w[0], w[1], w[2], w[3], w[4], w[5],
              w[6], w[7], w[8], w[9], w[10]);
    }
    if (const uint32_t which = link->ports.answer(data, length)) {
        const a14::PortStatus &p = link->ports.port[which - 1];
        if (link->ms > a14::ChargeLog::kStartMs) link->chargeLog.look(link->ms);
        link->chipsNow = true;                                  // the chips are printed with every announcement
        IOLog("A14 battery: at %u ms USB-C port %u connected=%u gives=%u power=%u partner=%u agreed=%x charging=%u, raw %x %x\n", link->ms, which,
              unsigned(p.connected()), unsigned(p.gives()), p.mode(), p.partner(), p.request(), p.charging(), p.word[0], p.word[2]);
    }
    // Once a minute and right after a sleep, to work out how much power the laptop uses.
    const a14::BatteryReading &r = battery.reading;
    if (fresh && (link->batteryWoke || !link->batteryBeat || link->ms - link->batteryBeat >= 60000)) {
        IOLog("A14 battery: %sat %u ms left=%u %s rate=%d %s external=%u charging=%u\n", link->batteryWoke ? "after the sleep, " : "", link->ms,
              r.left, r.inMah ? "mAh" : "mWh", r.rate, r.inMah ? "mA" : "mW", unsigned(r.external), unsigned(r.charging));
        if (a14_battery_ports())
            IOLog("A14 battery: USB-C rounds=%u last=%x failed=%u lost=%u news=%u lines=%u loops=%u way=%u, log answers=%u odd=%u text=%u\n", link->ports.rounds,
                  link->ports.cci, link->ports.failed, link->ports.lost, link->ports.news, link->ports.lines, link->ports.loops,
                  link->ports.way(), link->chargeLog.answers, link->chargeLog.odd, link->chargeLog.printed);
        link->batteryBeat = link->ms;
        link->batteryWoke = false;
    }
    if (fresh && r.external && link->ports.fed())
        IOLog("A14 battery: at %u ms the charger was accepted in its round %u, way %u\n", link->ms, link->ports.took, link->ports.first);
    if (fresh) a14_battery_took(&battery.reading, battery.model);
}

A14_RARE void linkIs(void *context, QcomGlinkChannel *, int up)
{
    IOLog("A14 audio: link to the sound part up=%d at %u ms\n", up, static_cast<SoundLink *>(context)->ms);
}

A14_RARE void linkGot(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *link = static_cast<SoundLink *>(context);
    uint32_t words[12] = {};
    const uint32_t count = length / 4 < 12 ? length / 4 : 12, step = link->sound.step;
    memcpy(words, data, 4 * count);
    if (player && player->graph().answer(words, length / 4)) return;
    if (recorder && recorder->answer(words, length / 4)) return;
    if (screen && screen->answer(words, length / 4)) return;
    const bool ours = link->sound.answer(link->ms, words, length / 4);
    // The framework may say "not yet" many times.
    if (link->sound.step == step && ours && link->sound.asks % 10 != 1) return;
    if (link->shown++ < 40) {
        IOLog("A14 audio: at %u ms step %u ask %u answer=%u from %x: %x, %u bytes: %x %x %x\n", link->ms, step, link->sound.asks, unsigned(ours),
              words[2], words[5], length, words[6], words[7], words[8]);
    }
}

// The headphone chip's registers are new here. Should they hang the machine, the mark makes the next start go without sound.
A14_RARE void openJack(Jack *fresh)
{
    const bool marked = &a14_sound_mark && a14_sound_mark(true), good = fresh->open();
    int is[8] = {};
    constexpr uint16_t regs[8] = {0x3401, 0x3402, 0x3403, 0x3404, 0x34b0, 0x3014, 0x346e, 0x3019};
    for (uint32_t i = 0; i < 8; ++i) is[i] = fresh->get(regs[i]);
    IOLog("A14 audio: headphone chip good=%u marked=%u, buses=%x %x links=%x %x devices=%x %x, receives at %u, lost=%u\n", unsigned(good),
          unsigned(marked), fresh->send.version, fresh->receive.version, fresh->send.link, fresh->receive.link, fresh->send.present(),
          fresh->receive.present(), fresh->ear, fresh->lost);
    IOLog("A14 audio: headphone chip %x %x %x %x kind=%x jack=%x event=%x result=%x\n", is[0], is[1], is[2], is[3], is[4], is[5], is[6], is[7]);
    if (marked) (void)a14_sound_mark(false);
    if (good && fresh->ear) jack = fresh;
}

A14_RARE void startPlayer(bool headphones)
{
    using G = a14::SoundGraph;
    if (a14_low_block_size < 0x10000) return;
    const uint64_t at = a14_low_block_base + a14_low_block_size - G::kRoom, heardAt = at - G::kRoom, earAt = heardAt - G::kRoom,
                   headsetAt = earAt - G::kRoom, hdmiAt = headsetAt - G::kRoom;
    auto *memory = static_cast<uint32_t *>(IOMalloc(3 * 4 * a14::SoundRing::kFrames));
    struct All { SpeakerRegisters registers; Player player; Recorder recorder; Jack jack; Screen screen; };
    auto *fresh = static_cast<All *>(IOMalloc(sizeof(All)));
    if (!memory || !fresh) return;
    new (&fresh->registers) SpeakerRegisters();
    new (&fresh->player) Player(fresh->registers, at, reinterpret_cast<uint32_t *>(phystokv(at)), earAt,
                                reinterpret_cast<uint32_t *>(phystokv(earAt)), memory);
    new (&fresh->recorder) Recorder(fresh->registers, heardAt, reinterpret_cast<uint32_t *>(phystokv(heardAt)), headsetAt,
                                    reinterpret_cast<uint32_t *>(phystokv(headsetAt)),
                                    memory + a14::SoundRing::kFrames);
    new (&fresh->screen) Screen(fresh->registers, hdmiAt, reinterpret_cast<uint32_t *>(phystokv(hdmiAt)), memory + 2 * a14::SoundRing::kFrames);
    const bool open = openMemory() && fresh->registers.open();
    if (open) {
        fresh->recorder.wanted = kTestRecords;
        if (headphones) openJack(new (&fresh->jack) Jack(fresh->registers));
        fresh->player.jack = fresh->recorder.jack = jack;
        __atomic_store_n(&recorder, &fresh->recorder, __ATOMIC_RELEASE);
        __atomic_store_n(&screen, &fresh->screen, __ATOMIC_RELEASE);
        __atomic_store_n(&player, &fresh->player, __ATOMIC_RELEASE);
    }
    IOLog("A14 audio: speakers offered to macOS=%u\n", unsigned(open && a14_sound_publish()));
}

A14_RARE void linkBell(void *bells) { static_cast<Window *>(bells)->write(0xc, 3 << 16); }  // the audio processor's, for messages

// The SPMI arbiter, for looking at the power delivery chips (A14PdChip.h). Without a mapping, or after a fault, a read says 0.
struct ChipWindows {
    static constexpr uint32_t kBase[3] = {0x0c400000, 0x0c432000, 0x0c440000}, kBytes[3] = {0x3000, 0x1000, 0x8000};
    volatile uint32_t *at[3] = {};
    volatile uint32_t *find(uint32_t address) const {
        for (unsigned i = 0; i < 3; ++i) if (address - kBase[i] < kBytes[i] && at[i]) return at[i] + (address - kBase[i]) / 4;
        return nullptr;
    }
    uint32_t read(uint32_t address) const {
        uint32_t value = 0;
        uint64_t esr = 0;
        auto *reg = find(address);
        return reg && yoga_safe_mmio_rd32(reg, &value, &esr) ? value : 0;
    }
    void write(uint32_t address, uint32_t value) const {
        uint64_t esr = 0;
        if (auto *reg = find(address)) (void)yoga_safe_mmio_wr32(reg, value, &esr);
    }
    void delay(uint32_t us) const { IODelay(us); }
};
constinit ChipWindows chipWindows = {};
constinit a14::PdChips<ChipWindows> pdChips(chipWindows);

A14_RARE void openPdChips()
{
    for (unsigned i = 0; i < 3; ++i) {
        IODeviceMemory *memory = IODeviceMemory::withRange(ChipWindows::kBase[i], ChipWindows::kBytes[i]);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        if (!map) return;
        chipWindows.at[i] = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    }
    const uint32_t found = pdChips.find();
    IOLog("A14 battery: %u power delivery chips, devices %x %x %x, owners %u %u %u, Type-C parts %u %u %u\n", found, pdChips.device[0],
          pdChips.device[1], pdChips.device[2], pdChips.owner[0], pdChips.owner[1], pdChips.owner[2], unsigned(pdChips.has[0][1]),
          unsigned(pdChips.has[1][1]), unsigned(pdChips.has[2][1]));
}

A14_RARE void lookAtPdChips(uint32_t ms)
{
    const uint64_t from = mach_absolute_time();
    const uint32_t before = pdChips.lines;
    pdChips.look([ms](uint32_t device, const a14::PdChips<ChipWindows>::Reading &r) {
        IOLog("A14 battery: at %u ms chip %x: 40=%02x 46=%02x 48=%02x 4a=%02x 4b=%02x 4c=%02x, Type-C 06=%02x 08=%02x 09=%02x 0b=%02x, failed=%x why=%u\n",
              ms, device, r.byte[0], r.byte[1], r.byte[2], r.byte[3], r.byte[4], r.byte[5], r.byte[6], r.byte[7], r.byte[8], r.byte[9], r.failed,
              r.why);
    });
    if (before == pdChips.lines || pdChips.lines % 16) return;
    uint64_t ns = 0;                                    // now and then, what a look costs
    absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
    IOLog("A14 battery: that look at the chips took %llu us, look %u\n", ns / 1000, pdChips.looks);
}

A14_RARE void talk(void *, wait_result_t)
{
    Window sharedMap, bells;
    auto *link = static_cast<SoundLink *>(IOMalloc(sizeof(SoundLink)));
    if (link && sharedMap.open(kShared, kSharedBytes) && bells.open(0x00408000, 0x1000)) {
        const Shared shared = {sharedMap.base};
        a14::Smem<Shared> memory(shared, kSharedBytes);
        const bool open = !memory.open(kApps, kAdsp);
        a14::Smem<Shared>::Item state = {}, out = {}, in = {};
        if (open) { state = memory.find(kLinkState); out = memory.find(kLinkOut); in = memory.find(kLinkIn); }
        const bool good = state.bytes >= 32 && out.bytes >= 4096 && in.bytes >= 4096 && !(out.bytes % 8) && !(in.bytes % 8);
        IOLog("A14 audio: link memory good=%u, %u bytes out, %u in\n", unsigned(good), out.bytes, in.bytes);
        if (good) {
            // Words: how far it has read, how far we have written, and the same for the other way.
            volatile uint32_t *at = sharedMap.base + state.offset / 4;
            const auto fifo = [&](uint32_t item) { return reinterpret_cast<volatile uint8_t *>(sharedMap.base) + item; };
            bzero(link, sizeof *link);
            new (&link->sound) a14::SoundTalk();
            qcom_glink_init(&link->glink, {at + 1, at, fifo(out.offset), out.bytes}, {at + 3, at + 2, fifo(in.offset), in.bytes}, linkBell, &bells);
            const QcomGlinkClient client = {linkIs, linkGot};
            QcomGlinkChannel *channel = qcom_glink_channel(&link->glink, "adsp_apps", SoundLink::kIntent, SoundLink::kIntents, link->room,
                                                           &client, link, 0);
            new (&link->battery) a14::BatteryTalk();
            new (&link->ports) a14::PortTalk();
            new (&link->chargeLog) a14::ChargeLog();
            const QcomGlinkClient batteryClient = {batteryIs, batteryGot}, logClient = {logIs, logGot};
            QcomGlinkChannel *batteryChannel = !a14_battery_wanted() ? nullptr :
                qcom_glink_channel(&link->glink, "PMIC_RTR_ADSP_APPS", SoundLink::kBatteryIntent, SoundLink::kBatteryIntents, link->batteryRoom,
                                   &batteryClient, link, 0);
            QcomGlinkChannel *logChannel = !batteryChannel || !a14_battery_ports() ? nullptr :
                qcom_glink_channel(&link->glink, "PMIC_LOGS_ADSP_APPS", SoundLink::kLogIntent, SoundLink::kLogIntents, link->logRoom, &logClient,
                                   link, 0);
            uint32_t logQuestion[a14::ChargeLog::kWords], logWords = 0;
            uint32_t batteryQuestion[a14::BatteryTalk::kMost], batteryWords = 0;
            uint64_t slept = a14_asleep_ticks;
            const uint64_t start = mach_absolute_time();
            uint32_t question[a14::SoundGraph::kMost], words = 0, reported = 0, testing = 0, looked = 0;
            bool started = false;
            uint32_t chipsAt = 0;
            bool videoSaid = false;
            if (logChannel) openPdChips();
            // The processor may block when nobody reads its messages, so this goes on, but slowly.
            for (;;) {
                uint64_t ns;
                absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
                link->ms = uint32_t(ns / 1000000);
                (void)qcom_glink_poll(&link->glink);
                const bool quick = link->ports.quick(link->ms);
                // The chips, every pass while a port is busy (3 ms) and once a second otherwise; only changes are printed.
                if (link->chipsNow) {
                    link->chipsNow = false;
                    pdChips.mark();
                    chipsAt = link->ms - 1000;
                }
                if (pdChips.chips && (quick || link->ms - chipsAt >= 1000)) {
                    chipsAt = link->ms;
                    lookAtPdChips(link->ms);
                }
                if (link->ports.awake(link->ms)) linkBell(&bells);          // nothing new for it, only so that it doesn't go to sleep
                if (link->ports.fresh() && !link->chargeLog.closely(link->ms) && link->chargeLog.close(link->ms))    // the first talk with a charger is the one that can work
                    IOLog("A14 charge log: closely from %u ms, a charger was plugged in\n", link->ms);
                if (batteryChannel && batteryChannel->up) {
                    if (const uint64_t sum = a14_asleep_ticks; slept != sum) {
                        uint64_t hz;
                        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
                        IOLog("A14 battery: slept %llu ms, before it left=%u rate=%d, read %u ms earlier\n", (sum - slept) * 1000 / hz,
                              link->battery.reading.left, link->battery.reading.rate, link->battery.age(link->ms));
                        slept = sum;
                        link->batteryWoke = true;
                        link->battery.refresh();
                    }
                    if (!batteryWords) batteryWords = link->battery.next(link->ms, batteryQuestion);
                    if (batteryWords && qcom_glink_send(&link->glink, batteryChannel, batteryQuestion, 4 * batteryWords) != QcomGlinkAgain)
                        batteryWords = 0;
                    if (__atomic_load_n(&a14_ports_dock, __ATOMIC_RELAXED)) link->ports.wantVideo();
                    __atomic_store_n(&a14_ports_video, link->ports.screen, __ATOMIC_RELEASE);
                    if (!videoSaid && link->ports.videoAsked()) {
                        videoSaid = true;
                        IOLog("A14 battery: at %u ms asked for the talk about video on the USB-C ports\n", link->ms);
                    }
                    if (!link->portBytes && a14_battery_ports()) link->portBytes = link->ports.next(link->ms, link->portWords);
                    if (link->portBytes && qcom_glink_send(&link->glink, batteryChannel, link->portWords, link->portBytes) != QcomGlinkAgain)
                        link->portBytes = 0;
                }
                if (logChannel && logChannel->up) {                         // printing takes time, so it mostly waits until the ports are quiet
                    if (!logWords) {
                        const bool ask = !quick || link->chargeLog.closely(link->ms) || link->chargeLog.dock(link->ms);
                        logWords = link->chargeLog.next(link->ms, logQuestion, link->ports.logs(), link->ports.load(link->ms), ask);
                    }
                    if (logWords && qcom_glink_send(&link->glink, logChannel, logQuestion, 4 * logWords) != QcomGlinkAgain) logWords = 0;
                }
                if (channel->up && !words) words = link->sound.next(link->ms, question);
                if (!started && link->ms >= kPlayerMs && link->sound.powered()) {
                    started = true;
                    startPlayer(link->sound.headphones());
                    if (recorder) testing = link->ms;
                }
                if (channel->up && !words && player) words = player->next(link->ms, question);
                if (testing && link->ms - testing >= kTestMs) {
                    testing = 0;
                    __atomic_fetch_and(&recorder->wanted, ~kTestRecords, __ATOMIC_RELEASE);
                }
                if (jack && link->ms - looked >= 100) {
                    looked = link->ms;
                    if (jack->changed()) IOLog("A14 audio: headphones plugged in=%u at %u ms\n", unsigned(jack->plugged), looked);
                    if (jack->checked(looked)) IOLog("A14 audio: headset microphone=%u, %d mV\n", unsigned(jack->mic), jack->mv);
                }
                if (channel->up && !words && recorder) words = recorder->next(link->ms, question);
                if (channel->up && !words && screen) {
                    screen->lanes = hdmi.lanes;
                    screen->offered = &hdmi.offered;
                    const uint32_t before = screen->broken;
                    words = screen->next(link->ms, question);
                    if (screen->broken != before) a14_sound_news();  // macOS goes back to the speakers
                }
                const bool sent = words && qcom_glink_send(&link->glink, channel, question, 4 * words) != QcomGlinkAgain;
                if (sent) words = 0;
                const uint32_t due = !reported ? 5000 : reported == 1 ? 60000 : ~0u;
                if (link->ms >= due) {
                    ++reported;
                    IOLog("A14 audio: link at %u ms: agreed=%u up=%u broken=%u step=%u asks=%u in=%u out=%u dropped=%u, others that called=%u: %s\n",
                          link->ms, link->glink.version_agreed, channel->up, link->glink.broken, link->sound.step, link->sound.asks,
                          link->glink.rx_messages, link->glink.tx_messages, link->glink.dropped, link->glink.unknown_opens,
                          link->glink.unknown_names);
                    if (batteryChannel)
                        IOLog("A14 battery: link up=%u answers=%u news=%u lost=%u strange=%u, USB-C version=%x last=%x failed=%u lost=%u news=%u lines=%u\n",
                              batteryChannel->up, link->battery.answers, link->battery.news, link->battery.lost, link->battery.strange,
                              link->ports.version, link->ports.cci, link->ports.failed, link->ports.lost, link->ports.news, link->ports.lines);
                }
                if (sent) continue;
                const bool busy = quick || (player && player->busy()) || (recorder && recorder->busy()) || (screen && screen->busy() && !screen->broken) || (!link->sound.done() && link->ms < 60000);
                assert_wait_timeout(event_t(&player), THREAD_UNINT, busy ? 3 : 100, NSEC_PER_MSEC);
                (void)thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }
    if (link) IOFree(link, sizeof *link);
}

A14_RARE void startTalk()
{
    thread_t thread = nullptr;
    if (kernel_thread_start(talk, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
}  // namespace

// For macOS (A14SoundService.cpp). Starting waits until samples are taken, so that the first ones are heard.
extern "C" bool a14_sound_run(bool on)
{
    Player *p = __atomic_load_n(&player, __ATOMIC_ACQUIRE);
    if (!p) return false;
    __atomic_store_n(&p->wanted, uint32_t(on), __ATOMIC_RELEASE);
    if (!on) return true;
    thread_wakeup(event_t(&player));
    for (uint32_t ms = 0; ms < 2000; ms += 5) {
        if (__atomic_load_n(&p->broken, __ATOMIC_ACQUIRE)) return false;
        if (__atomic_load_n(&p->playing, __ATOMIC_ACQUIRE)) return true;
        IOSleep(5);
    }
    return false;
}

// Returns whether the sound goes to headphones.
extern "C" bool a14_sound_write(const void *samples, uint32_t frames, uint32_t cycle, int decibels)
{
    Player *p = __atomic_load_n(&player, __ATOMIC_ACQUIRE);
    if (!p) return false;
    if (!frames || !p->playing) return p->ears();
    __atomic_store_n(&p->asked, decibels, __ATOMIC_RELAXED);
    p->ring.write(static_cast<const uint32_t *>(samples), frames, cycle);
    return p->ears();
}

// A screen at the HDMI socket that takes sound (A14Hdmi.cpp). With a null name its link goes, and without lanes too the screen as well: that returns when
// nothing uses the link any more, after at most two seconds.
extern "C" bool a14_hdmi_sound(const char *name, bool (*lanes)(bool))
{
    if (name) {
        strlcpy(hdmi.name, name, sizeof hdmi.name);
        hdmi.lanes = lanes;
        __atomic_store_n(&hdmi.offered, 1u, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&hdmi.named, 1u, __ATOMIC_ACQ_REL)) a14_sound_news();
        return true;
    }
    if (!lanes && __atomic_exchange_n(&hdmi.named, 0u, __ATOMIC_ACQ_REL)) a14_sound_news();
    if (!__atomic_exchange_n(&hdmi.offered, 0u, __ATOMIC_SEQ_CST)) return true;
    thread_wakeup(event_t(&player));
    Screen *s = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    for (uint32_t ms = 0; s && ms < 2000 && __atomic_load_n(&s->on, __ATOMIC_SEQ_CST); ms += 5) IOSleep(5);
    return !s || !__atomic_load_n(&s->on, __ATOMIC_ACQUIRE);
}

// The same for macOS as a14_sound_run and a14_sound_write. The name, or false when there is no such screen.
extern "C" bool a14_hdmi_sound_name(char *name, uint32_t bytes)
{
    Screen *s = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    if (!s || __atomic_load_n(&s->broken, __ATOMIC_RELAXED) || !__atomic_load_n(&hdmi.named, __ATOMIC_ACQUIRE)) return false;
    strlcpy(name, hdmi.name, bytes);
    return true;
}
extern "C" bool a14_hdmi_sound_run(bool on)
{
    Screen *s = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    if (!s) return false;
    __atomic_store_n(&s->wanted, uint32_t(on), __ATOMIC_RELEASE);
    if (!on) return true;
    thread_wakeup(event_t(&player));
    for (uint32_t ms = 0; ms < 2000 && !__atomic_load_n(&s->broken, __ATOMIC_ACQUIRE); ms += 5) {
        if (__atomic_load_n(&s->playing, __ATOMIC_ACQUIRE)) return true;
        IOSleep(5);
    }
    return false;
}
extern "C" void a14_hdmi_sound_write(const void *samples, uint32_t frames, uint32_t cycle)
{
    Screen *s = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    if (s && __atomic_load_n(&s->playing, __ATOMIC_ACQUIRE)) s->ring.write(static_cast<const uint32_t *>(samples), frames, cycle);
}

// The same for the microphones, from when macOS starts to record until it stops.
extern "C" bool a14_mic_run(bool on)
{
    Recorder *r = __atomic_load_n(&recorder, __ATOMIC_ACQUIRE);
    if (!r) return false;
    if (!on) {
        __atomic_fetch_and(&r->wanted, ~kMacRecords, __ATOMIC_RELEASE);
        return true;
    }
    __atomic_fetch_or(&r->wanted, kMacRecords, __ATOMIC_RELEASE);
    thread_wakeup(event_t(&player));
    for (uint32_t ms = 0; ms < 2000 && !__atomic_load_n(&r->broken, __ATOMIC_ACQUIRE); ms += 5) {
        if (__atomic_load_n(&r->recording, __ATOMIC_ACQUIRE)) {
            r->ring.clear();
            return true;
        }
        IOSleep(5);
    }
    return false;
}

// Exactly as many frames as asked for, or none.
extern "C" bool a14_mic_read(void *samples, uint32_t frames, uint32_t cycle)
{
    Recorder *r = __atomic_load_n(&recorder, __ATOMIC_ACQUIRE);
    if (!r) return false;
    __atomic_store_n(&r->cycle, cycle, __ATOMIC_RELAXED);
    return r->ring.take(static_cast<uint32_t *>(samples), frames, true);
}

// Starts the full image from a14-adsp.bin in memory. Calls leave(context) right before the small one stops: until then nothing has
// changed, and from then on the USB-C ports may drop out. leave writes the mark (A14Adsp.h) and lets go of the drive, or returns false
// to call it off. Returns 0 when it did not come to that, 1 when the full image runs, and -1
// when it does not. In the last two cases the drive has to be started again.
extern "C" A14_RARE int a14_adsp_start(const uint8_t *file, uint32_t bytes, bool (*leave)(void *), void *context)
{
    unsigned mode = 0;
    a14::AdspFiles files;
    if (!PE_parse_boot_argn("a14-audio", &mode, sizeof mode) || mode != 1) return 0;
    const bool whole = bytes >= files.kPage && files.open(file) && files.bytes() <= bytes &&
                       crc32(0, file + files.kPage, files.bytes() - files.kPage) == files.crc;
    a14::SignedImage tree, program;
    const bool fits = whole && tree.open(files.tree(file), files.treeBytes, kTree, kTreeRoom) &&
                      program.open(files.program(file), files.programBytes, kProgram, kProgramRoom);
    IOLog("A14 audio: files whole=%u fit=%u, %u and %u bytes\n", unsigned(whole), unsigned(fits), files.treeBytes, files.programBytes);
    if (files.marked) {
        IOLog("A14 audio: the last start hung or lost the drive here, not started\n");
        return 0;
    }
    if (!fits || !ours(kTree, kTreeRoom) || !ours(kProgram, kProgramRoom)) return 0;

    Window sharedMap;
    Mailbox mailbox;
    a14::PowerMailbox<Mailbox> power(mailbox);
    A14Rpmh<Window> rails("A14 audio");
    if (!sharedMap.open(kShared, kSharedBytes) || !mailbox.ram.open(0x0c300000, 0x1000) || !mailbox.bells.open(0x00408000, 0x1000) ||
        !rails.open()) return 0;
    const Shared shared = {sharedMap.base};
    a14::Smem<Shared> memory(shared, kSharedBytes);
    if (memory.open(kApps, kAdsp)) return 0;
    const auto states = memory.find(kStatesIn), ourStates = memory.find(kStatesOut), link = memory.find(kLinkState);
    // Where the processor says how it is: its state named slave-kernel.
    uint32_t stateAt = 0, index = 0;
    memory.states(states, [&](const char *name, uint32_t) {
        if (!strncmp(name, "slave-kernel", 16)) stateAt = states.offset + 36 + 20 * index;
        ++index;
    });
    const bool told = stateAt && link.bytes >= 16 && states.bytes >= 340 && ourStates.bytes >= 340 && power.open() && power.send("{class: image, res: load_state, name: adsp, val: on}");
    IOLog("A14 audio: state=%x, power controller told=%u\n", stateAt ? shared.read(stateAt) : 0, unsigned(told));
    if (!told) return 0;
    rails.level("lcx.lvl");
    rails.level("lmx.lvl");
    rails.rail("ldob12", 1200);  // the amplifiers' supplies, which are on in Linux at all times
    rails.rail("ldob15", 1800);
    rails.rail("ldob1", 1800);   // and the microphones'
    // The USB-C ports' power delivery transmitters are fed through ldob2 and ldob14, which the charging firmware asks for itself, and those
    // through the converter bob1, which it does not. Linux asks for bob1 in its forced mode whenever one of its regulators is on; nothing
    // here did. With the converter left in a light-load mode the first receipt for a charger's offer may come out too weak, and the logs
    // of a14-usb-45 to 49 show just that receipt being lost and the next one being heard. Not proven. 3296 mV is inside Linux's range
    // for this laptop (3008 to 3960) and leaves room above the 3072 mV regulators. a14-battery=4 leaves this vote out.
    unsigned battery = 1;
    PE_parse_boot_argn("a14-battery", &battery, sizeof battery);
    if (battery != 4) rails.rail("bobb1", 3296);

    if (!leave(context)) return 0;
    const Answer small = call(kStop, 1, kSmallImage), smallTree = call(kStop, 1, kSmallTreeImage);
    IOLog("A14 audio: small image stopped=%lld/%llu, its tree=%lld/%llu\n", small.error, small.value, smallTree.error, smallTree.value);
    // Nobody is on the other side now. Its old state and the old talk must not count for the new image.
    sharedMap.write(stateAt, 0);
    for (uint32_t i = 0; i < 4; ++i) sharedMap.write(link.offset + 4 * i, 0);
    SharedWrites writes = {sharedMap};
    a14::StateTalk<SharedWrites> talk(writes, ourStates.offset, states.offset);
    const auto bell = [&] { mailbox.bells.write(0xc, 3 << 16 | 2); };  // the audio processor's, for the states
    const auto showTalk = [&](uint32_t ms) {
        IOLog("A14 audio: %u ms, its version=%x states=%x flags=%x, ours=%x flags=%x\n", ms, talk.seen[1], talk.seen[3], talk.seen[4],
              shared.read(ourStates.offset + 4), shared.read(ourStates.offset + 16));
    };
    IOLog("A14 audio: our states were version=%x states=%x flags=%x\n", shared.read(ourStates.offset + 4), shared.read(ourStates.offset + 12),
          shared.read(ourStates.offset + 16));
    talk.begin();
    bell();
    showTalk(0);

    IOBufferMemoryDescriptor *treeMeta = nullptr, *programMeta = nullptr;
    const bool started = place(tree, kTreeImage, kTree, kTreeRoom, treeMeta) && start(kTreeImage) &&
                         place(program, kProgramImage, kProgram, kProgramRoom, programMeta) && start(kProgramImage);
    uint32_t state = 0, ms = 0, answers = 0;
    for (; started && ms < 5000 && !(state & 3); ++ms) {
        IOSleep(1);
        if (talk.answer()) {
            bell();
            if (answers++ < 8) showTalk(ms);
        }
        state = shared.read(stateAt);
    }
    const bool ready = (state & 3) == 2;
    IOLog("A14 audio: full image ready=%u state=%x after %u ms, %u answers\n", unsigned(ready), state, ms, answers);
    if (ready) startTalk();
    else {
        (void)call(kStop, 1, kProgramImage);
        (void)call(kStop, 1, kTreeImage);
    }
    OSSafeReleaseNULL(treeMeta);
    OSSafeReleaseNULL(programMeta);
    return ready ? 1 : -1;
}

// Tells the always-on processor something, for the GPU (YogaAdrenoRuntime.cpp).
extern "C" A14_RARE bool a14_power_say(const char *text)
{
    Mailbox mailbox;
    a14::PowerMailbox<Mailbox> power(mailbox);
    return mailbox.ram.open(0x0c300000, 0x1000) && mailbox.bells.open(0x00408000, 0x1000) && power.open() && power.send(text);
}

extern "C" A14_RARE void a14_audio_probe(void)
{
    unsigned mode = 0;
    if (!PE_parse_boot_argn("a14-audio", &mode, sizeof mode) || mode != 1) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(look, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
