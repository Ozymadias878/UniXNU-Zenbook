// SPDX-License-Identifier: GPL-2.0-only
// The HDMI socket as macOS's second screen, or a screen on the second USB-C port: whichever is there first, one at a time. The class that macOS
// sees follows UniXNU-sheng's ShengExternalDisplay.cpp (BSD-2-Clause-Patent), A14HdmiLink.h drives the hardware, and this file joins them. One
// thread waits for a screen to be plugged in, brings the link up and looks after it; another copies each of WindowServer's pictures into one of
// two buffers, because the display controller reads plain addresses below 4 GB only. The laptop's own panel stays with NativeLegacyDisplay and
// A14Beam.h.
#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "A14HdmiLink.h"
#include "../yoga-usb/A14Rpmh.h"
#include "../yoga-usb/A14Scale.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void a14_hdmi_static_init(void) __asm__("__GLOBAL__sub_I_A14Hdmi.cpp");
bool yoga_safe_mmio_rd32(const volatile uint32_t *, uint32_t *, uint64_t *);
bool yoga_safe_mmio_wr32(volatile uint32_t *, uint32_t, uint64_t *);
void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
void flush_dcache64(addr64_t address, unsigned count, int physical);
uint64_t mach_continuous_time(void);
int a14_drive_mark(uint32_t at, int value);     // YogaUsbTransport.cpp
extern uint32_t a14_ports_video;                // A14Audio.cpp: a screen on the second USB-C port, as in A14PortTalk.h
bool a14_ports_screen(uint32_t how, bool again);        // A14Ports.cpp
extern uint64_t a14_hdmi_block_base, a14_hdmi_block_size;
vm_map_address_t phystokv(uint64_t pa);
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail);
bool a14_hdmi_sound(const char *name, bool (*lanes)(bool));     // A14Audio.cpp
void a14_hdmi_test(IOService *display, uint32_t width, uint32_t height, uint32_t shownWidth, uint32_t shownHeight, const uint8_t *(*front)(void));     // YogaDisplay.cpp

IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint64_t native_legacy_surface_plane_stride(OSObject *, uint32_t);
uint64_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);
void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_swap_info_dispatch(void *display, void *blob);
IOReturn native_legacy_relbufinfo_notify_dispatch(void *display, uint32_t swapID, uint64_t time1, uint64_t time2);
void native_legacy_hotplug_notify(void *display, uint64_t state);
OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf, uint32_t colorimetry, bool,
                                   const OSDictionary *, const OSDictionary *, const OSDictionary *, const OSSet *);
}
IOReturn a14SendAsyncResult(io_user_reference_t *reference, IOReturn result, io_user_reference_t *args, UInt32 count, IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

#define A14_RARE __attribute__((noinline, cold, minsize))

namespace {

struct Window {
    volatile uint32_t *base = nullptr;
    uint32_t start = 0, bytes = 0;
    A14_RARE bool open(uint64_t address, uint32_t length) {
        IODeviceMemory *memory = IODeviceMemory::withRange(address, length);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;     // for good
        OSSafeReleaseNULL(memory);
        base = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        start = uint32_t(address);
        bytes = length;
        return base != nullptr;
    }
    uint32_t read(uint32_t reg) const {
        uint32_t value = 0;
        if (reg < bytes) (void)yoga_safe_mmio_rd32(base + reg / 4, &value, nullptr);
        return value;
    }
    void write(uint32_t reg, uint32_t value) const { if (reg < bytes) (void)yoga_safe_mmio_wr32(base + reg / 4, value, nullptr); }
};

// Physical addresses for A14HdmiLink.h.
struct Hardware {
    Window windows[9];
    unsigned count;
    A14_RARE bool add(uint32_t address, uint32_t bytes) { return count < 9 && windows[count].open(address, bytes) && ++count; }
    const Window *find(uint32_t address) const {
        for (unsigned i = 0; i < count; ++i) if (address - windows[i].start < windows[i].bytes) return windows + i;
        return nullptr;
    }
    uint32_t read(uint32_t address) const { const Window *w = find(address); return w ? w->read(address - w->start) : 0; }
    void write(uint32_t address, uint32_t value) const { if (const Window *w = find(address)) w->write(address - w->start, value); }
    void sleep(unsigned ms) const { IOSleep(ms); }
    void delay(unsigned us) const { if (us < 1000) IODelay(us); else IOSleep((us + 999) / 1000); }
};
using Link = a14::HdmiLink<Hardware>;

uint64_t ticksOf(uint64_t ns) { uint64_t t = 0; nanoseconds_to_absolutetime(ns, &t); return t; }
uint64_t nsOf(uint64_t ticks) { uint64_t ns = 0; absolutetime_to_nanoseconds(ticks, &ns); return ns; }

constexpr uint32_t kMarkAt = 25;    // in the header of a14-adsp.bin (A14Adsp.h)
constexpr int kTry = 1;             // the next one after a change that makes new tries worthwhile
constexpr int kFastMark = 0x80;     // a mode with a faster clock than the usual is on trial
constexpr int kPlugMark = 0x40;     // a screen on the USB-C port is
constexpr uint32_t kHdmiThere = 1;  // the socket in use, or the USB-C port's word, which is above 0xff

// The link, its two buffers and the picture in hand. `lock` is held by whoever talks to the hardware; nobody waits for the display's gate
// while holding it.
bool closing;       // the Mac is shutting down or restarting in order

struct Board {
    IOLock *lock;
    Hardware *hardware;
    Link *link;
    bool fake;                              // the emulator, which has none of this
    uint8_t *pixels[2];
    uint32_t address[2], stride, bytes, front;
    bool dark;
    bool off, changed;                      // the link is off for a sleep; macOS chose another mode meanwhile
    uint8_t edid[512];                      // of the screen that macOS was told of, to know it again after a sleep
    uint32_t edidBytes;
    ShengDpTiming mode;
    uint32_t toldWidth, toldHeight;         // the size that macOS draws for; another one than the mode's while that stands in for one that did not work
    a14::HdmiTrial trial;
    ShengDpTiming refused[4];               // modes that did not work, until the next start of macOS
    unsigned refusedCount;
    int marks;                              // kFastMark and kPlugMark, as they are on the drive
    bool slowOnly;                          // the last start ended while a faster mode was on trial
    bool noPlug;                            // or while a screen on the USB-C port was
    uint32_t plug;                          // the USB-C port's word that the link was set up with, 0 for the HDMI socket
    uint8_t chip[4];                        // the HDMI chip's words about its socket
    // For the log
    uint32_t shown, unfinished, missed, copyUs, copyMostUs, losses, underruns;

    bool isRefused(const ShengDpTiming &m) const {
        if (slowOnly && m.pixel_clock_khz > a14::HdmiLimits::kUsual) return true;
        for (unsigned i = 0; i < refusedCount; ++i) if (a14::sameMode(refused[i], m)) return true;
        return false;
    }
    A14_RARE void refuse(const ShengDpTiming &m, const char *why) {
        if (!isRefused(m)) refused[refusedCount < 4 ? refusedCount++ : 3] = m;
        trial.mode = m;
        IOLog("A14 HDMI: %ux%u@%u goes: %s, after %u ms pictures=%u dry=%u wrong=%u lost=%u\n", trial.mode.h_active, trial.mode.v_active, trial.mode.refresh_hz,
              why, trial.ms, trial.frames, trial.dry, trial.wrong, trial.lost);
        trial.on = false;
    }
    A14_RARE bool mark(int bits) {
        if (bits && __atomic_load_n(&closing, __ATOMIC_ACQUIRE)) return false;
        if (bits != marks && a14_drive_mark(kMarkAt, bits ? bits | kTry << 2 : 0) < 0) return false;
        marks = bits;
        return true;
    }
    // Which socket has a screen: the one in use as long as that has it, or else any.
    uint32_t there(bool up) const {
        if (fake) return kHdmiThere;
        const uint32_t port = noPlug ? 0 : __atomic_load_n(&a14_ports_video, __ATOMIC_ACQUIRE);
        if (up && plug) return port;
        return link->plugged() ? kHdmiThere : up ? 0 : port;
    }
    bool moved(uint32_t now) const { return plug && a14::PlugWatch::gone(plug, now); }
    // Power for the socket's part of the link. The USB-C port has a chip of its own before the plug, which comes first, as in Linux.
    A14_RARE a14::HdmiStep reach() {
        if (plug && !a14_ports_screen(plug, false)) return a14::kHdmiNoPower;
        const a14::HdmiStep step = link->start();
        return step ? step : link->ask();
    }
    A14_RARE void halt() {
        link->stop();
        if (plug) (void)a14_ports_screen(0, false);
    }
    // The USB-C port's part up to the point where a dock can be asked, and off again.
    A14_RARE bool ready(uint32_t port, a14::PlugStep step) {
        static uint32_t first[Link::kWords], now[Link::kWords], where[Link::kWords], times;
        // One that hangs the machine must not do so again at the next start, when it may still be plugged in.
        if (!mark(marks | kPlugMark)) return false;
        take();
        link->stop();
        plug = port;
        link->use(a14::kPlugSocket, port & 0x80, !(port & 1));      // pins 4 and 6 leave two lanes to USB 3
        a14::HdmiStep good = step != a14::kPlugLinkAgain && !a14_ports_screen(port, step == a14::kPlugChipAgain) ? a14::kHdmiNoPower : link->start();
        const unsigned words = good ? 0 : link->picture(times ? now : first, where);
        unsigned other = 0;
        IOLog("A14 HDMI: the USB-C port's part is on, port=%x how=%d step=%d times=%u\n", port, step, good, times);
        if (words && !times++) {
            for (unsigned i = 0; i < words; i += 8)
                IOLog("A14 HDMI: part %x: %x %x %x %x %x %x %x %x\n", where[i], first[i], first[i + 1], first[i + 2], first[i + 3], first[i + 4], first[i + 5], first[i + 6], first[i + 7]);
        } else for (unsigned i = 0; i < words; ++i) {
            if (first[i] != now[i] && ++other <= 24) IOLog("A14 HDMI: not as the first time: %x is %x, was %x\n", where[i], now[i], first[i]);
        }
        if (other) IOLog("A14 HDMI: %u of %u differ\n", other, words);
        give();
        return !good;
    }
    A14_RARE void unready() {
        take();
        halt();
        give();
    }
    void take() { IOLockLock(lock); }
    void give() { IOLockUnlock(lock); }
    A14_RARE bool room(const ShengDpTiming &m) {
        const uint32_t row = (uint32_t(m.h_active) * 4 + 255) & ~255u, need = (row * m.v_active + 16383) & ~16383u;
        // The VM has no low memory in one piece on this laptop, so the kernel kept a block back (patches/xnu/a14-hdmi-memory.patch).
        if (need > a14_hdmi_block_size / 2) {
            IOLog("A14 HDMI: no memory, %u bytes of %llu\n", need, a14_hdmi_block_size / 2);
            return false;
        }
        for (unsigned i = 0; i < 2; ++i) {
            address[i] = uint32_t(a14_hdmi_block_base + i * (a14_hdmi_block_size / 2));
            pixels[i] = reinterpret_cast<uint8_t *>(phystokv(address[i]));
        }
        bytes = need;
        stride = row;
        front = 0;
        for (uint8_t *p : pixels) {
            bzero(p, bytes);
            CleanPoC_DcacheRegion(vm_offset_t(p), bytes);
        }
        return true;
    }
    // Brings the link up in this mode, with a black picture or again with the one that was there: macOS sends a picture only when it changes.
    A14_RARE bool start(const ShengDpTiming &m, bool same = false) {
        if (!fake) link->linkOff();
        if (!same && !room(m)) return false;
        mode = m;
        if (!same) dark = false;
        if (off) {
            changed |= !same;
            return true;
        }
        if (fake) return true;
        const bool fresh = !same || changed;
        changed = false;
        // A faster mode that hangs the machine must not do so again at each start, when macOS chooses it by itself.
        if (fresh && m.pixel_clock_khz > a14::HdmiLimits::kUsual) (void)mark(marks | kFastMark);
        a14::HdmiStep step = link->link(m);
        const a14::HdmiState &s = link->state;
        IOLog("A14 HDMI: link=%d rate=%u lanes=%u order=%x pll=%x %x phy=%x errors=%u status=%x refused=%u after=%x\n", step, s.rate, s.lanes, s.order, s.pll, s.common, s.phy,
              s.auxErrors, s.status, s.refused, s.after);
        if (step) return false;
        (void)link->ranDry();
        step = link->show(m, address[front], stride, !same || dark);
        const uint32_t before = link->frames();
        IOSleep(100);
        IOLog("A14 HDMI: %ux%u@%u clock=%u picture=%d ready=%x frames=%u line=%u waiting=%u\n", m.h_active, m.v_active, m.refresh_hz, m.pixel_clock_khz,
              step, s.ready, link->frames() - before, link->line(), unsigned(link->waiting()));
        if (fresh) trial.begin(m);
        return !step;
    }
    void flip(uint32_t buffer) {
        front = buffer;
        if (!fake) link->flip(address[buffer], stride, dark);
    }
    // Goes over to a mode that works and takes the picture along. macOS sends a new one only when something changes.
    A14_RARE bool standIn(const ShengDpTiming &m) {
        const uint32_t row = (uint32_t(m.h_active) * 4 + 255) & ~255u, need = (row * m.v_active + 16383) & ~16383u;
        if (!bytes || need > a14_hdmi_block_size / 2) return false;
        if (m.h_active != mode.h_active || m.v_active != mode.v_active) {
            const size_t room = 2 * sizeof(uint64_t) * size_t(m.h_active);
            auto *line = static_cast<uint64_t *>(IOMallocData(room));
            if (!line) return false;
            const a14::Fit all = {{0, 0, mode.h_active, mode.v_active}, {0, 0, m.h_active, m.v_active}, m.h_active, m.v_active};
            all.draw(pixels[!front], row, pixels[front], stride, 0, m.v_active, line);
            IOFreeData(line, room);
            front = !front;
            stride = row;
            bytes = need;
            CleanPoC_DcacheRegion(vm_offset_t(pixels[front]), bytes);
        }
        return start(m, true);
    }
    void darken(bool on) {
        take();
        dark = on;
        if (bytes) flip(front);
        give();
    }
    // When the screen began the picture that it shows now.
    uint64_t began() {
        const uint64_t now = mach_absolute_time(), lines = uint32_t(mode.v_active) + mode.v_blank, line = fake || !link->state.showing ? 0 : link->line();
        const uint64_t each = uint64_t(mode.h_active + mode.h_blank) * 1000000 / (mode.pixel_clock_khz ? mode.pixel_clock_khz : 1);
        return now - ticksOf((line < lines ? line : 0) * each);
    }
    // The screen's sound goes over the same link, so it stops before that does. Not with the lock held: the sound's thread takes it (soundLanes).
    // gone: the screen as well.
    A14_RARE void quiet(bool gone);
    A14_RARE void loud();
    A14_RARE void sleep();
    A14_RARE bool wake();
};
Board board;

bool soundLanes(bool on)
{
    board.take();
    const bool ok = !board.fake && board.link->sound(on);
    board.give();
    return ok;
}
void Board::quiet(bool gone)
{
    if (!a14_hdmi_sound(nullptr, gone ? nullptr : soundLanes)) IOLog("A14 HDMI: the sound did not stop\n");
}
void Board::loud()
{
    const ShengDpEdidInfo &info = link->state.info;
    if (fake || off || plug || !info.audio_supported) return;      // the sound goes to controller 2 only
    (void)a14_hdmi_sound(info.name[0] ? info.name : "HDMI", soundLanes);
}
// The Mac goes to sleep. macOS keeps the screen, its modes and its settings; only the link goes, as when the cable is pulled.
void Board::sleep()
{
    quiet(false);
    take();
    if (!fake) halt();
    off = true;
    changed = false;
    give();
    IOLog("A14 HDMI: off for a sleep\n");
}
// False when the screen does not answer (yet) or is another one.
bool Board::wake()
{
    take();
    a14::HdmiState &s = link->state;
    a14::HdmiStep step = a14::kHdmiDone;
    if (!fake) {
        step = reach();
        if (!step) a14::hdmiNumbered(s);
    }
    const bool known = !step && (fake || (s.edidBytes == edidBytes && !memcmp(s.edid, edid, edidBytes)));
    if (known) off = false;
    const bool ok = known && start(mode, true);
    if (!ok) {
        if (!fake) halt();
        off = true;
    }
    trial.fresh = true;         // no measure of the mode
    give();
    IOLog("A14 HDMI: back after a sleep=%u, ask=%d the same screen=%u\n", unsigned(ok), step, unsigned(known));
    if (ok) loud();
    return ok;
}

bool plainPixels(OSObject *surface)
{
    const uint32_t format = native_legacy_surface_format(surface), planes = native_legacy_surface_planes(surface);
    return (format == 0x42475241 && !planes) || (format == 0x26424741 && planes <= 1) || (format == 0x62336138 && planes == 2);
}
// As a14PixelStride in scripts/build-yoga-display.py.
uint64_t pixelStride(OSObject *surface)
{
    if (native_legacy_surface_planes(surface) != 2) return native_legacy_surface_stride(surface);
    const uint64_t row = native_legacy_surface_width(surface) * 4, given = native_legacy_surface_plane_stride(surface, 0);
    return given >= row ? given : (row + 63) & ~63ull;
}
bool set(OSDictionary *d, const char *key, uint64_t value)
{
    OSNumber *n = OSNumber::withNumber(value, 32);
    const bool ok = n && d->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
}
bool set(OSDictionary *d, const char *key, const char *value)
{
    OSString *s = OSString::withCString(value);
    const bool ok = s && d->setObject(key, s);
    OSSafeReleaseNULL(s);
    return ok;
}
OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *d = OSDictionary::withCapacity(3);
    if (d) { set(d, "X", x); set(d, "Y", y); }
    return d;
}

constexpr uint32_t kColor = 200, kTiming = 2000;    // what macOS calls the colour format and the first mode

}  // namespace

class A14HdmiScreen final : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(A14HdmiScreen)
    struct SwapInfo { uint32_t swapID, pad; uint64_t words[5]; };
    static_assert(sizeof(SwapInfo) == 48, "the family's SwapInfoBlob");
    struct View { IOMemoryDescriptor *memory; IOMemoryMap *map; uint32_t used; };

    bool powered, connected;
    IOPMPowerState states[2];
    ShengDpTiming modes[SHENG_DP_MAX_MODES];
    unsigned modeCount, active;
    uint32_t width, height, hz, remap;
    uint64_t interval, lastBegan;
    IOTimerEventSource *refresh;
    IOService *child;
    const OriginalLegacySwapRequest *volatile checked[16];
    SwapInfo info[6];
    unsigned infoRead, infoWrite;
    // The picture in hand. The gate fills it in while `busy` is off, and the copying thread sends it back.
    const OriginalLegacySwapRequest *flying;
    IOLock *lock;
    bool busy, blank, kicking, again;
    IOMemoryDescriptor *picture;
    uint64_t pictureStride;
    a14::Fit fit;
    // Of the copying thread
    View views[4];
    uint32_t clock;

    bool replace(const OriginalLegacySwapRequest *request, const OriginalLegacySwapRequest *becomes) {
        for (auto &c : checked) {
            const OriginalLegacySwapRequest *expected = request;
            if (__atomic_compare_exchange_n(&c, &expected, becomes, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
        }
        return false;
    }
    bool isChecked(const OriginalLegacySwapRequest *request) const {
        for (const auto &c : checked) if (request && __atomic_load_n(&c, __ATOMIC_ACQUIRE) == request) return true;
        return false;
    }
    bool wanted() const {
        const void *head = nullptr;
        memcpy(&head, reinterpret_cast<const uint8_t *>(this) + kLegacyVsyncClients, sizeof head);
        return head != nullptr;
    }

    // There is no interrupt for the start of a picture here, so a timer asks the display controller where it is.
    static void tick(OSObject *object, IOTimerEventSource *timer) {
        auto *self = static_cast<A14HdmiScreen *>(object);
        if (!self->connected) return;
        if (!self->wanted()) { timer->setTimeoutMS(100); return; }
        const uint64_t began = board.began(), now = mach_absolute_time();
        // Near the end of a picture the timer came early: that one was told already.
        if (began - self->lastBegan > self->interval / 2) {
            self->lastBegan = began;
            native_legacy_vsync_notify(self, began, mach_continuous_time() - (now - began), self->interval);
        }
        const uint64_t next = began + self->interval + ticksOf(100000);
        timer->setTimeoutUS(next > now ? uint32_t(nsOf(next - now) / 1000) + 1 : 1000);
    }

    void finish(const OriginalLegacySwapRequest *request) {
        if (!activateOnlyPendingSwap(request)) return;
        replace(request, nullptr);
        IOMobileFramebufferLegacy::completeCurrentSwap();
    }
    // Lets go of all that is waiting, for a screen that is gone or gets another mode.
    void drain() {
        flying = nullptr;
        for (unsigned i = 0; i < 16; ++i) {
            const OriginalLegacySwapRequest *request = pendingSwapRequest();
            if (!request || !activateOnlyPendingSwap(request)) break;
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        for (auto &c : checked) __atomic_store_n(&c, nullptr, __ATOMIC_RELEASE);
    }
    void kick() {
        if (!powered || !connected || flying || busy) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!isChecked(request)) return;
        const auto *bytes = reinterpret_cast<const uint8_t *>(request);
        OSObject *surface = nullptr;
        memcpy(&surface, bytes + kRequestSurfaces, sizeof surface);
        IOMemoryDescriptor *memory = surface ? native_legacy_surface_descriptor(surface) : nullptr;
        if (surface && !memory) { finish(request); again = true; return; }
        if (memory) memory->retain();
        IOLockLock(lock);
        flying = request;
        busy = true;
        blank = !surface;
        picture = memory;
        pictureStride = surface ? pixelStride(surface) : 0;
        const uint32_t before = fit.from.width << 16 | fit.from.height;
        fit = fitOf(request);
        static uint32_t told;
        if (surface && before != (fit.from.width << 16 | fit.from.height) && told < 20) {
            ++told;
            IOLog("A14 HDMI: a picture of %ux%u goes to %ux%u at %u,%u\n", fit.from.width, fit.from.height, fit.to.width, fit.to.height, fit.to.x, fit.to.y);
        }
        IOLockWakeup(lock, &busy, true);
        IOLockUnlock(lock);
    }
    a14::Fit fitOf(const OriginalLegacySwapRequest *request) const {
        a14::Fit f = {{}, {}, width, height};
        memcpy(&f.from, reinterpret_cast<const uint8_t *>(request) + kRequestRect0, sizeof f.from);
        memcpy(&f.to, reinterpret_cast<const uint8_t *>(request) + kRequestRect1, sizeof f.to);
        return f;
    }

    const uint8_t *view(IOMemoryDescriptor *memory, uint64_t bytes) {
        View *pick = views;
        for (View &v : views) {
            if (v.memory == memory) { v.used = ++clock; return v.map->getLength() >= bytes ? reinterpret_cast<const uint8_t *>(v.map->getVirtualAddress()) : nullptr; }
            if (!v.memory || (pick->memory && v.used < pick->used)) pick = &v;
        }
        IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!map || !map->getVirtualAddress() || map->getLength() < bytes) { OSSafeReleaseNULL(map); return nullptr; }
        forget(*pick);
        memory->retain();
        *pick = {memory, map, ++clock};
        return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    }
    static void forget(View &v) {
        OSSafeReleaseNULL(v.map);
        OSSafeReleaseNULL(v.memory);
        v.used = 0;
    }
    // WindowServer hands a picture over when its GPU work is queued, not when it is drawn.
    static void waitForGpu() {
        const uint64_t since = mach_absolute_time(), limit = ticksOf(100000000);
        uint32_t target = 0, submitted = 0, retired = 0, detail[3] = {};
        for (bool started = false;;) {
            if (native_adreno_fences_detail(&submitted, &retired, detail)) {
                if (!started) target = submitted;
                started = true;
                if (int32_t(retired - target) >= 0) return;
            } else if (detail[2] != 1) return;      // the GPU is off or has failed; 1 is a busy lock
            if (mach_absolute_time() - since >= limit) { ++board.unfinished; return; }
            uint64_t deadline;
            clock_interval_to_deadline(200, kMicrosecondScale, &deadline);
            assert_wait_deadline(&board.unfinished, THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
    void present() {
        const uint32_t rows = fit.from.y + fit.from.height;
        const uint8_t *from = blank ? nullptr : view(picture, pictureStride * rows);
        if (from) waitForGpu();
        board.take();
        const uint64_t begin = mach_absolute_time();
        // The mode may have changed since the gate looked.
        const bool good = board.bytes && fit.width == board.toldWidth && fit.height == board.toldHeight;
        if (good && (fit.width != board.mode.h_active || fit.height != board.mode.v_active)) fit = fit.onto(board.mode.h_active, board.mode.v_active);
        const uint32_t to = !board.front;
        if (good && !blank && from) {
            uint32_t first = 0, last = 0;
            fit.reads(0, fit.height, first, last);
            if (last > first) flush_dcache64(addr64_t(from + first * pictureStride), unsigned((last - first) * pictureStride), false);
            uint8_t *out = board.pixels[to];
            if (fit.whole()) {
                for (uint32_t row = 0; row < fit.height; ++row) memcpy(out + uint64_t(row) * board.stride, from + row * pictureStride, 4ull * fit.width);
            } else if (auto *line = static_cast<uint64_t *>(IOMallocData(2 * sizeof(uint64_t) * size_t(fit.width)))) {
                fit.draw(out, board.stride, from, pictureStride, 0, fit.height, line);
                IOFreeData(line, 2 * sizeof(uint64_t) * size_t(fit.width));
            }
            CleanPoC_DcacheRegion(vm_offset_t(out), size_t(board.stride) * fit.height);
        } else if (good && blank) {
            bzero(board.pixels[to], board.bytes);
            CleanPoC_DcacheRegion(vm_offset_t(board.pixels[to]), board.bytes);
        }
        if (good && (blank || from)) {
            board.flip(to);
            ++board.shown;
        }
        const uint32_t us = uint32_t(nsOf(mach_absolute_time() - begin) / 1000);
        board.copyUs += us;
        if (us > board.copyMostUs) board.copyMostUs = us;
        board.give();
        // The old buffer is free when the screen has begun with the new one.
        const uint64_t since = mach_absolute_time(), limit = ticksOf(60000000);
        while (good && !board.fake && __atomic_load_n(&connected, __ATOMIC_RELAXED) && board.link->state.showing && board.link->waiting()) {
            if (mach_absolute_time() - since > limit) { ++board.missed; break; }
            uint64_t deadline;
            clock_interval_to_deadline(300, kMicrosecondScale, &deadline);
            assert_wait_deadline(&board.missed, THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
    static IOReturn presented(OSObject *object, void *, void *, void *, void *) {
        auto *self = static_cast<A14HdmiScreen *>(object);
        const OriginalLegacySwapRequest *request = self->flying;    // null when it was given up on meanwhile
        self->busy = false;
        self->flying = nullptr;
        if (request) self->finish(request);
        self->kickSwapQueue();
        return kIOReturnSuccess;
    }
    static void copier(void *argument, wait_result_t) {
        auto *self = static_cast<A14HdmiScreen *>(argument);
        for (;;) {
            IOLockLock(self->lock);
            while (!self->busy) {
                if (!self->connected) for (View &v : self->views) forget(v);
                IOLockSleep(self->lock, &self->busy, THREAD_UNINT);
            }
            IOLockUnlock(self->lock);
            self->present();
            OSSafeReleaseNULL(self->picture);
            self->getWorkLoop()->runAction(presented, self);
        }
    }

    void announce(bool on) {
        OriginalLegacyStateRequest request = {0, on, 0, on, 1, {}};
        applyStateRequest(&request, false);
    }
    void choose(unsigned index) {
        active = index;
        width = modes[index].h_active;
        height = modes[index].v_active;
        installBootDimensions(width, height);
        setProperty("DisplayWidth", width, 32);
        setProperty("DisplayHeight", height, 32);
        setProperty("DPTimingModeId", kTiming + index, 32);
        pace(modes[runs(index)]);
    }
    // Which mode runs for this one.
    unsigned runs(unsigned index) const {
        const unsigned other = board.isRefused(modes[index]) ? a14::hdmiStandIn(modes, modeCount, index) : index;
        return other < modeCount ? other : index;
    }
    void pace(const ShengDpTiming &m) {
        hz = m.refresh_hz ? m.refresh_hz : 60;
        interval = ticksOf(1000000000ull / hz);
        native_legacy_set_refresh_properties(this);
    }
    A14_RARE bool describe();

public:
    // On the gate. The mode in use did not work: another one takes its place, and macOS keeps the screen, its modes and its settings.
    static IOReturn standIn(OSObject *object, void *, void *, void *, void *) {
        auto *self = static_cast<A14HdmiScreen *>(object);
        if (!self->connected || !board.isRefused(board.mode)) return kIOReturnSuccess;      // macOS was faster
        const unsigned other = self->runs(self->active);
        if (other == self->active) return kIOReturnUnsupported;
        const ShengDpTiming &m = self->modes[other];
        board.quiet(false);
        board.take();
        const bool ok = board.standIn(m);
        board.give();
        if (!ok) return kIOReturnError;
        self->pace(m);
        board.loud();
        IOLog("A14 HDMI: %ux%u@%u stands in for %ux%u@%u\n", m.h_active, m.v_active, m.refresh_hz, self->width, self->height,
              self->modes[self->active].refresh_hz);
        return kIOReturnSuccess;
    }
    // For the emulator's test.
    static IOReturn pick(OSObject *object, void *index, void *, void *, void *) {
        return static_cast<A14HdmiScreen *>(object)->setDigitalOutMode(kColor, kTiming + uint32_t(uintptr_t(index)));
    }
    unsigned count() const { return modeCount; }
    const ShengDpTiming &at(unsigned index) const { return modes[index]; }

    // On the gate, by the thread that looks after the socket.
    static IOReturn plugged(OSObject *object, void *in, void *, void *, void *) {
        auto *self = static_cast<A14HdmiScreen *>(object);
        const bool on = in != nullptr;
        if (on == self->connected) return kIOReturnSuccess;
        if (on) {
            if (!self->describe()) { IOLog("A14 HDMI: no description\n"); return kIOReturnError; }
            self->choose(self->active);
        } else {
            self->refresh->cancelTimeout();
            self->drain();
        }
        self->connected = on;
        self->announce(on);
        native_legacy_hotplug_notify(self, on);
        if (on) self->refresh->setTimeoutMS(1);
        IOLog("A14 HDMI: told macOS connected=%u modes=%u %ux%u@%u\n", unsigned(on), self->modeCount, self->width, self->height, self->hz);
        return kIOReturnSuccess;
    }
    A14_RARE bool offer(const a14::HdmiState &state) {
        const a14::HdmiLimits fits = a14::hdmiLimits(state, board.chip, board.fake ? 575000 : board.link->displayKHz());
        // Modes that did not work stay in the list, as long as another one can stand in for them.
        modeCount = a14::hdmiModes(state.info, fits, modes, active, [](const ShengDpTiming &) { return false; });
        if (modeCount && board.isRefused(modes[active]))
            modeCount = a14::hdmiModes(state.info, fits, modes, active, [](const ShengDpTiming &m) { return board.isRefused(m); });
        IOLog("A14 HDMI: most kHz lanes=%u chip=%u screen=%u display=%u\n", fits.link, fits.chip, fits.screen, fits.display);
        for (unsigned i = 0; i < state.info.mode_count; ++i) {
            const ShengDpTiming &m = state.info.modes[i];
            IOLog("A14 HDMI: the screen has %ux%u@%u clock=%u fits=%u refused=%u\n", m.h_active, m.v_active, m.refresh_hz, m.pixel_clock_khz,
                  unsigned(fits(m)), unsigned(board.isRefused(m)));
        }
        return modeCount != 0;
    }
    const ShengDpTiming &chosen() const { return modes[active]; }
    A14_RARE void addChild(const a14::HdmiState &state);

    bool startHardware() override {
        modes[0] = {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 1};
        modeCount = 1;
        width = 1920;
        height = 1080;
        hz = 60;
        interval = ticksOf(16666667);
        installBootDimensions(width, height);
        if (!installDefaultSurface(width, height)) return false;
        setProperty("IOMFBUUID", "A14A14A1-0000-5000-8000-48444D490001");
        setProperty("external", kOSBooleanTrue);
        setProperty("SupportRelbufInfoCb", 1ull, 32);
        OSDictionary *layers = OSDictionary::withCapacity(1);
        if (layers && set(layers, "MaxNumLayers", 1)) setProperty("IOMFBNumLayers", layers);
        OSSafeReleaseNULL(layers);
        native_legacy_hotplug_notify(this, 0);      // nothing there until a link is up
        return true;
    }
    bool start(IOService *provider) override {
        if (!IOMobileFramebufferLegacy::start(provider)) return false;
        announce(true);
        states[0].version = states[1].version = 1;
        states[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        powered = initialized;
        if (powered) {
            provider->joinPMtree(this);
            if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateToPriv(1);
        }
        lock = IOLockAlloc();
        refresh = IOTimerEventSource::timerEventSource(this, tick);
        thread_t thread = nullptr;
        if (!lock || !refresh || getWorkLoop()->addEventSource(refresh) || kernel_thread_start(copier, this, &thread) != KERN_SUCCESS) return false;
        thread_deallocate(thread);
        return true;
    }
    bool isMainDisplay() override { return false; }
    bool getRefreshAttributes(uint64_t *words, bool fixed) override {
        if (!IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed) || !words) return false;
        const uint64_t each = (1ull << 32) / (hz ? hz : 60), ticks = ticksOf((each * 1000000000ull) >> 32);
        words[0] = each;
        words[1] = ticks;
        if (fixed) {
            words[2] = each;
            words[3] = ticks;
        }
        return true;
    }
    IOReturn setPowerState(unsigned long state, IOService *device) override {
        if (powered && state > 1) return kIOReturnUnsupported;
        if (powered && connected) board.darken(!state);
        return IOMobileFramebufferLegacy::setPowerState(state, device);
    }
    IOReturn setDigitalOutMode(uint32_t color, uint32_t timing) override {
        const uint32_t index = timing - kTiming;
        if (color != kColor || index >= modeCount) return kIOReturnBadArgument;
        if (index == active) return kIOReturnSuccess;
        const unsigned before = active;
        if (connected) drain();
        choose(index);
        if (!connected) return kIOReturnSuccess;
        board.quiet(false);
        board.take();
        board.toldWidth = width;
        board.toldHeight = height;
        bool ok = board.start(modes[runs(index)]);
        if (!ok && modes[index].pixel_clock_khz > a14::HdmiLimits::kUsual && !board.isRefused(modes[index])) {
            board.refuse(modes[index], "no link");
            const ShengDpTiming &m = modes[runs(index)];
            ok = runs(index) != index && board.start(m);
            if (ok) pace(m);
        }
        if (!ok) {
            choose(before);
            board.toldWidth = width;
            board.toldHeight = height;
            (void)board.start(modes[runs(before)]);
        }
        board.give();
        board.loud();
        announce(true);
        return ok ? kIOReturnSuccess : kIOReturnError;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        const auto *bytes = reinterpret_cast<const uint8_t *>(request);
        const auto word = [&](unsigned at) { uint32_t v = 0; memcpy(&v, bytes + at, 4); return v; };
        unsigned reason = 1;
        if (powered && connected && request) {
            OSObject *surfaces[4] = {}, *surface;
            memcpy(surfaces, bytes + kRequestSurfaces, sizeof surfaces);
            surface = surfaces[0];
            const uint32_t updated = word(kRequestMasks), disabled = word(kRequestMasks + 4), background = word(kRequestMasks + 8);
            reason = 2;
            if (surfaces[1] || surfaces[2] || surfaces[3] || word(kRequestDims) != width || word(kRequestDims + 4) != height) {
            } else if (!surface) {
                // Nothing to show, or a plain colour, which becomes black too.
                const bool colour = updated == disabled && updated >> 31 && !(updated & 0x7ffffff0);
                reason = native_legacy_blank_state(updated, disabled, background) || colour ? 0 : 3;
            } else if (surface->metaCast("IOSurface") && native_legacy_single_layer_state(updated, disabled, background)) {
                const a14::Fit f = fitOf(request);
                IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
                reason = !plainPixels(surface) ? 4 : !f.valid(native_legacy_surface_width(surface), native_legacy_surface_height(surface)) ? 5 :
                    memory && native_legacy_surface_bounds(f.from.x + f.from.width, f.from.y + f.from.height, pixelStride(surface),
                                                           native_legacy_surface_allocation(surface), memory->getLength()) ? 0 : 6;
            }
        }
        replace(request, nullptr);
        if (!reason && !replace(nullptr, request)) reason = 7;
        static uint32_t refused;
        if (reason && refused++ < 6) {
            OSObject *surface = nullptr;
            if (request) memcpy(&surface, bytes + kRequestSurfaces, sizeof surface);
            IOLog("A14 HDMI: refused reason=%u power=%u connected=%u layers=%x/%x/%x size=%ux%u format=%x planes=%u\n", reason, unsigned(powered), unsigned(connected),
                  request ? word(kRequestMasks) : 0, request ? word(kRequestMasks + 4) : 0, request ? word(kRequestMasks + 8) : 0,
                  request ? word(kRequestDims) : 0, request ? word(kRequestDims + 4) : 0, surface ? native_legacy_surface_format(surface) : 0,
                  surface ? native_legacy_surface_planes(surface) : 0);
        }
        return !reason;
    }
    void kickSwapQueue() override {
        if (kicking) { again = true; return; }
        kicking = true;
        do {
            again = false;
            kick();
        } while (again);
        kicking = false;
    }
    // macOS waited five seconds for a picture.
    bool cancelSwapsAfterTimeout() override {
        IOLog("A14 HDMI: a picture took 5 s, busy=%u\n", unsigned(busy));
        flying = nullptr;
        for (auto &c : checked) __atomic_store_n(&c, nullptr, __ATOMIC_RELEASE);
        return false;
    }

    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *, uint32_t) override {
        auto *self = reinterpret_cast<uint8_t *>(this);
        const uint8_t *swap = nullptr;
        memcpy(&swap, self + kLegacyCurrentSwap, sizeof swap);
        uint32_t dropped = 0, second = 0;
        if (swap) memcpy(&dropped, swap + kRequestDropReasons, 4);
        if (!swap || dropped) return kIOReturnUnsupported;
        const uint64_t shown = connected ? board.began() : mach_absolute_time();
        memcpy(self + kLegacySwapInfoTime, &shown, 8);
        if (swapID) (void)native_legacy_relbufinfo_notify_dispatch(this, swapID, shown, shown);
        SwapInfo &to = info[infoWrite];
        to = {};
        to.swapID = swapID;
        to.words[0] = shown;
        memcpy(&to.words[2], swap + kRequestSwapInfoA, 8);
        memcpy(&second, swap + kRequestSwapInfoB, 4);
        to.words[3] = second;
        uint16_t held = 0;
        memcpy(&held, self + kLegacySwapInfoHeld, 2);
        if (held) {
            infoWrite = (infoWrite + 1) % 6;
            if (infoWrite == infoRead) infoRead = (infoRead + 1) % 6;
            return kIOReturnSuccess;
        }
        for (; infoRead != infoWrite; infoRead = (infoRead + 1) % 6) native_legacy_swap_info_dispatch(this, &info[infoRead]);
        native_legacy_swap_info_dispatch(this, &to);
        return kIOReturnSuccess;
    }
    IOReturn doSwapInfoNotify(void *request, const void *blob) override {
        auto *r = static_cast<uint8_t *>(request);
        const auto *from = static_cast<const SwapInfo *>(blob);
        uint32_t mask = 0;
        uint64_t last = 0;
        memcpy(&mask, r + kNotifyMask, 4);
        memcpy(&last, r + kNotifyLastTime, 8);
        io_user_reference_t args[12] = {mask, from->swapID};
        unsigned count = 2;
        for (unsigned i = 0; i < 5; ++i) {
            if (!(mask >> i & 1)) continue;
            const uint64_t value = i != 1 ? from->words[i] : last && from->words[0] >= last ? from->words[0] - last : 0;
            const bool halves = mask >> 31;
            if (count + 1 + halves > 12) continue;
            args[count++] = halves ? uint32_t(value) : value;
            if (halves) args[count++] = value >> 32;
        }
        if (from->words[0]) memcpy(r + kNotifyLastTime, &from->words[0], 8);
        return a14SendAsyncResult(reinterpret_cast<io_user_reference_t *>(r + kNotifyAsyncReference), kIOReturnSuccess, args, count, kIOUserNotifyOptionCanDrop);
    }
    IOReturn setNotifyTagMaskGated(uint32_t type, void *request, uint32_t mask) override {
        if (type != 3) return kIOReturnBadArgument;
        memcpy(static_cast<uint8_t *>(request) + kNotifyMask, &mask, 4);
        return kIOReturnSuccess;
    }
    IOReturn setFrameInfoNotificationState(void *request, bool enable) override {
        if (!enable && request) {
            bzero(static_cast<uint8_t *>(request) + kNotifyMask, 4);
            bzero(static_cast<uint8_t *>(request) + kNotifyLastTime, 8);
        }
        return kIOReturnSuccess;
    }
    IOReturn getDotPitch(uint32_t *pitch) override {
        if (!pitch) return kIOReturnBadArgument;
        const uint32_t cm = board.link->state.info.width_cm;
        *pitch = cm ? (width * 254 + cm * 50) / (cm * 100) : 96;
        return kIOReturnSuccess;
    }
    IOReturn supportedFrameInfo(uint32_t, uint32_t *count, char *key, uint32_t *mask) override {
        if (!count || !key || !mask) return kIOReturnBadArgument;
        *count = *mask = 0;
        bzero(key, 64);
        return kIOReturnUnsupported;
    }
    bool finfoSupportIOSharedQueue() override { return false; }
    IOReturn factoryPortal(void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn executeFactoryConfigurations() override { return kIOReturnUnsupported; }
    IOReturn notifyCrcReady(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setDisplayDevice(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(void *) override { return kIOReturnSuccess; }
    IOReturn setColorRemapMode(uint32_t mode) override { remap = mode; return kIOReturnSuccess; }
    IOReturn getColorRemapMode(uint32_t *mode) override {
        if (mode) *mode = remap;
        return mode ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn swapSetColorMatrix(void *, uint32_t, uint32_t) override { return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(A14HdmiScreen, IOMobileFramebufferLegacy)

// What macOS wants to know of the screen, from what the screen says of itself.
bool A14HdmiScreen::describe()
{
    const a14::HdmiState &state = board.link->state;
    const auto name = [](OSObject *element, uint64_t id, uint32_t score) {
        memcpy(reinterpret_cast<uint8_t *>(element) + 16, &id, 8);
        memcpy(reinterpret_cast<uint8_t *>(element) + 24, &score, 4);
    };
    // Colorimetry 1, plain sRGB: any other makes QuartzCore draw in 10 bits (ShengExternalDisplay.cpp).
    OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
    if (!color) return false;
    name(color, kColor, kColor);
    const OSObject *first = color;
    OSArray *colors = OSArray::withObjects(&first, 1), *timings = OSArray::withCapacity(modeCount);
    OSDictionary *all = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8), *primaries = OSDictionary::withCapacity(3),
                 *transport = OSDictionary::withCapacity(2), *source = OSDictionary::withCapacity(6), *scaling = OSDictionary::withCapacity(2),
                 *white = point(20493, 21561);
    bool ok = colors && timings && all && product && primaries && transport && source && scaling && white;
    for (unsigned i = 0; ok && i < modeCount; ++i) {
        const ShengDpTiming &m = modes[i];
        uint32_t t[20] = {};
        t[1] = uint32_t(m.h_active) + m.h_blank;
        t[2] = m.h_active;
        t[3] = m.h_sync_width;
        t[4] = m.h_blank - m.h_front_porch - m.h_sync_width;
        t[5] = m.h_front_porch;
        t[7] = !m.h_sync_neg;
        t[9] = uint32_t(m.v_active) + m.v_blank;
        t[10] = m.v_active;
        t[11] = m.v_sync_width;
        t[12] = m.v_blank - m.v_front_porch - m.v_sync_width;
        t[13] = m.v_front_porch;
        t[14] = uint32_t(m.refresh_hz) << 16;
        t[17] = m.pixel_clock_khz * 1000;
        OSObject *timing = native_legacy_ioav_timing(t, 2, 4);
        ok = timing != nullptr;
        if (!ok) break;
        name(timing, kTiming + i, i == active ? 200000 : 100000 - i);
        native_legacy_ioav_timing_colors(timing, colors);
        ok = timings->setObject(timing);
        timing->release();
    }
    if (ok) {
        set(product, "ManufacturerID", state.info.mfg[0] ? state.info.mfg : "UNK");
        set(product, "ProductID", state.info.product_id);
        set(product, "SerialNumber", uint64_t(board.plug != 0));         // another number at the USB-C port: HdmiLink::own
        set(product, "ProductName", state.info.name[0] ? state.info.name : "HDMI");
        static const struct { const char *name; uint32_t x, y; } kPrimaries[] = {{"Red", 41943, 21627}, {"Green", 19661, 39322}, {"Blue", 9830, 3932}};
        for (const auto &p : kPrimaries) if (OSDictionary *at = point(p.x, p.y)) { primaries->setObject(p.name, at); at->release(); }
        set(white, "Gamma", 144179);
        all->setObject("SupportsPQEOTF", kOSBooleanFalse);
        all->setObject("ProductAttributes", product);
        all->setObject("Chromaticity", primaries);
        all->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue);
        all->setObject("DefaultWhitePoint", white);
        all->setObject("SupportsStandby", kOSBooleanTrue);
        const ShengDpTiming &m = modes[active];
        const struct { const char *key; uint32_t value; } numbers[] = {
            {"ContinuousFrequencySupport", 3}, {"NativeFormatHorizontalPixels", m.h_active}, {"NativeFormatVerticalPixels", m.v_active},
            {"PreciseAspectRatio", (uint32_t(m.h_active) << 16) / m.v_active}, {"MaxHorizontalImageSize", state.info.width_cm},
            {"MaxVerticalImageSize", state.info.height_cm}};
        for (const auto &n : numbers) if (n.value) set(all, n.key, n.value);
        set(transport, "Upstream", "DisplayPort");
        set(transport, "Downstream", "HDMI");
        set(source, "MaxSrcBufferWidth", 16384);
        set(source, "MaxSrcBufferHeight", 16384);
        set(source, "MaxSrcRectWidth", 8192);
        set(source, "MaxSrcRectTotal", uint64_t(0));
        set(source, "IOMFBMaxCompressedSizeInBytes", uint64_t(0));
        // As the laptop's own panel says it. WindowServer offers other sizes only for a screen that can stretch and shrink a picture
        // ("min, max scale" in SkyLight's GenerateModeListForDisplay); a14::Fit does that here.
        set(scaling, "RGBLayer_MinScaleFraction", 4);
        set(scaling, "RGBLayer_MaxScale", 4);
        ok = setProperty("DisplayAttributes", all) && setProperty("Transport", transport) && setProperty("ColorElements", colors) &&
             setProperty("TimingElements", timings) && setProperty("IOMFBMaxSrcPixels", source) && setProperty("IOMFBScalingLimits", scaling);
    }
    OSObject *const mine[] = {color, colors, timings, all, product, primaries, transport, source, scaling, white};
    for (OSObject *o : mine) if (o) o->release();
    return ok;
}

// The IODisplay below the screen, which is where parts of macOS look for its name. As in scripts/build-yoga-display.py, IODisplay itself is
// abstract in this kernel. Not on the gate, and before the screen is told of.
void A14HdmiScreen::addChild(const a14::HdmiState &state)
{
    OSData *edid = OSData::withBytes(state.edid, state.edidBytes);
    if (edid && setProperty("NativeDisplayEDID", edid) && !child) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *made = OSMetaClass::allocClassWithName("IODisplay");
        if (!made) made = OSMetaClass::allocClassWithName("AppleDisplay");
        IOService *display = made && made->metaCast("IODisplay") ? OSDynamicCast(IOService, made) : nullptr;
        if (display && display->init()) {
            display->setName("HDMI");
            if (display->attach(this)) child = display;
        }
        if (!child) OSSafeReleaseNULL(made);
    }
    if (edid && child) {
        child->setProperty("IODisplayEDID", edid);
        child->setProperty("DisplayVendorID", uint64_t(state.edid[8] << 8 | state.edid[9]), 32);
        child->setProperty("DisplayProductID", uint64_t(state.edid[10] | state.edid[11] << 8), 32);
    }
    OSSafeReleaseNULL(edid);
}

namespace {

A14_RARE A14HdmiScreen *publish()
{
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) a14_hdmi_static_init();
    if (!handle || OSMetaClass::postModLoad(handle)) return nullptr;
    IOService *parent = IOService::getResourceService();
    IORegistryEntry *tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    auto *nub = new IOService;
    auto *screen = OSTypeAlloc(A14HdmiScreen);
    static const char type[] = "ext-display-subsystem";
    if (!parent || !tree || !nub || !screen || !nub->init() || !screen->init()) return nullptr;
    nub->setName("A14Hdmi");
    nub->setProperty("device_type", const_cast<char *>(type), sizeof type);
    nub->setProperty("external", kOSBooleanTrue);
    if (!nub->attach(parent) || !nub->start(parent)) return nullptr;
    nub->setName("dispext0", gIODTPlane);
    SInt32 score = 0;
    const bool attached = nub->attachToParent(tree, gIODTPlane) && screen->probe(nub, &score) == screen && screen->attach(nub);
    tree->release();
    return attached && screen->start(nub) ? screen : nullptr;
}

// What the emulator says instead of a screen.
A14_RARE void pretend(a14::HdmiState &state)
{
    state.caps.max_link_rate_khz = 810000;
    state.caps.max_lanes = 4;
    state.info.mode_count = 5;
    state.info.modes[0] = {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 1};
    state.info.modes[1] = {74250, 1280, 370, 110, 40, 720, 30, 5, 5, 60, 0, 0, 0};
    state.info.modes[2] = {297000, 1920, 280, 88, 44, 1080, 45, 4, 5, 120, 0, 0, 0};
    state.info.modes[3] = {346500, 1920, 160, 48, 32, 1080, 83, 3, 5, 144, 0, 0, 0};
    state.info.modes[4] = {594000, 3840, 560, 176, 88, 2160, 90, 8, 10, 60, 0, 0, 0};
    // and an HDMI Forum block that allows 600 MHz
    static const uint8_t forum[] = {2, 3, 12, 0, 3 << 5 | 7, 0xd8, 0x5d, 0xc4, 1, 120, 0, 0};
    memcpy(state.edid + 128, forum, sizeof forum);
    state.edidBytes = 256;
}
const uint8_t *frontPixels() { return board.pixels[board.front]; }

// The pictures, and then the same with each faster mode, which works at first and then does not.
A14_RARE void test(A14HdmiScreen *screen)
{
    a14_hdmi_test(screen, board.mode.h_active, board.mode.v_active, board.mode.h_active, board.mode.v_active, frontPixels);
    IOWorkLoop *gate = screen->getWorkLoop();
    for (unsigned i = 0; i < screen->count(); ++i) {
        const ShengDpTiming fast = screen->at(i);
        if (fast.pixel_clock_khz <= a14::HdmiLimits::kUsual) continue;
        const IOReturn picked = gate->runAction(A14HdmiScreen::pick, screen, reinterpret_cast<void *>(uintptr_t(i)));
        const bool ran = !picked && a14::sameMode(board.mode, fast);
        board.take();
        board.refuse(fast, "a test");
        board.give();
        const IOReturn stood = gate->runAction(A14HdmiScreen::standIn, screen);
        IOLog("A14 HDMI test: %ux%u@%u ran=%u stands in=%x %ux%u@%u %s\n", fast.h_active, fast.v_active, fast.refresh_hz, unsigned(ran), unsigned(stood),
              board.mode.h_active, board.mode.v_active, board.mode.refresh_hz, ran && !stood && !a14::sameMode(board.mode, fast) ? "good" : "FAIL");
        a14_hdmi_test(screen, fast.h_active, fast.v_active, board.mode.h_active, board.mode.v_active, frontPixels);
    }
    // A usual one for what comes after a sleep (a14-sleep-test).
    (void)gate->runAction(A14HdmiScreen::pick, screen, nullptr);
    IOLog("A14 HDMI test: modes=%u done\n", screen->count());
}

// watch: for the USB-C port, whose part is on already.
A14_RARE bool connect(A14HdmiScreen *screen, uint32_t where, const a14::PlugWatch *watch)
{
    static bool supplied;
    static uint8_t known[512];              // the last description that came through the USB-C port
    static uint32_t knownBytes;
    a14::HdmiState &s = board.link->state;
    if (!supplied && !board.fake) {
        A14Rpmh<Window> rails("A14 HDMI");
        supplied = rails.open() && rails.rail("ldod2", 912) && rails.rail("ldoj2", 1256);
        if (!supplied) return false;
    }
    const uint32_t plug = watch ? where : 0;
    board.take();
    board.plug = plug;
    if (!plug) board.link->use(a14::kHdmiSocket, false, false);
    a14::HdmiStep step = board.fake ? a14::kHdmiDone : plug ? board.link->look(watch->rouse(), watch->asks & 1) : board.reach();
    if (board.fake) pretend(s);
    else {
        if (!step && plug && watch->strict() && !(s.sinks & 0x3f)) step = a14::kHdmiNoPicture;
        // A dock is asked up to 80 times: only what is new, and every tenth.
        static uint32_t was;
        const uint32_t now = plug ? s.steps << 8 | uint32_t(step) << 4 | watch->stage | 1u << 31 : 0;
        const bool tell = !plug || !step || now != was || watch->asks % 10 == 0;
        was = now;
        if (tell && plug) IOLog("A14 HDMI: the dock, stage=%u look=%u answered=%x roused=%u busy=%x\n", watch->stage, watch->asks, s.steps, unsigned(watch->rouse()), s.busy);
        if (tell) IOLog("A14 HDMI: ask=%d chip=%02x %02x %02x %02x sinks=%x screen=%u bytes %s %s sound=%u modes=%u errors=%u status=%x reads=%u refusals=%x refused=%u after=%x\n", step, s.dpcd[0], s.dpcd[1], s.dpcd[2],
              s.dpcd[3], s.sinks, s.edidBytes, s.info.mfg, s.info.name, s.info.audio_supported, s.info.mode_count, s.auxErrors, s.status,
              s.reads, s.refusals, s.refused, s.after);
        if (plug && !step) {
            memcpy(known, s.edid, sizeof known);
            knownBytes = s.edidBytes;
        } else if (plug && step == a14::kHdmiNoPicture && watch->blind() && s.sinks & 0x3f && board.link->assume(known, knownBytes)) {
            step = a14::kHdmiDone;
            IOLog("A14 HDMI: the dock does not say which screen it is, taken for %s with %u modes, known=%u\n", s.info.name, s.info.mode_count, unsigned(knownBytes != 0));
        }
    }
    if (!step && !board.fake) {
        a14::hdmiNumbered(s);
        board.link->chip(board.chip);
        IOLog("A14 HDMI: chip's socket=%02x %02x %02x %02x\n", board.chip[0], board.chip[1], board.chip[2], board.chip[3]);
    }
    board.off = false;
    board.edidBytes = s.edidBytes;
    memcpy(board.edid, s.edid, sizeof board.edid);
    bool ok = !step && screen->offer(s);
    if (ok) {
        board.toldWidth = screen->chosen().h_active;
        board.toldHeight = screen->chosen().v_active;
        ok = board.start(screen->chosen());
    }
    if (!ok && !board.fake) {
        if (plug) board.link->linkOff();                // the rest stays on, see PlugWatch
        else board.halt();
    }
    board.give();
    if (!ok) return false;
    screen->addChild(s);
    if (screen->getWorkLoop()->runAction(A14HdmiScreen::plugged, screen, screen)) return false;
    board.loud();
    return true;
}

A14_RARE void disconnect(A14HdmiScreen *screen)
{
    screen->getWorkLoop()->runAction(A14HdmiScreen::plugged, screen, nullptr);
    board.quiet(true);
    board.take();
    if (!board.fake) board.halt();
    board.bytes = 0;
    board.off = false;
    board.give();
}

// What a14_hdmi_sleep asks of the thread below, and its answer.
uint32_t sleepAsked, sleepDone, watching;

void work(void *mode, wait_result_t)
{
    board.fake = reinterpret_cast<uintptr_t>(mode) == 2;
    // A start that did not come back from here leaves its mark. After two of those the next one leaves the socket alone, and the one after
    // that tries again.
    int mark = board.fake ? 0 : -1;
    for (unsigned i = 0; i < 300 && mark < 0; ++i) {
        IOSleep(200);
        mark = a14_drive_mark(kMarkAt, -1);
    }
    if (mark > 0 && mark & (kFastMark | kPlugMark)) {
        board.slowOnly = mark & kFastMark;
        board.noPlug = mark & kPlugMark;
        IOLog("A14 HDMI: the last start ended with a trial, so this time no faster mode=%u, no screen on USB-C=%u\n", unsigned(board.slowOnly), unsigned(board.noPlug));
        mark = 0;
    }
    const int tries = mark >> 2 == kTry ? mark & 3 : 0;
    bool go = mark >= 0 && tries < 2;
    if (!board.fake && mark >= 0) go = a14_drive_mark(kMarkAt, go ? kTry << 2 | (tries + 1) : 0) >= 0 && go;
    board.lock = IOLockAlloc();
    board.hardware = IOMallocType(Hardware);
    board.link = static_cast<Link *>(IOMallocZeroData(sizeof(Link)));
    if (board.link) new (board.link) Link(*board.hardware);
    Hardware &h = *board.hardware;
    go = go && board.lock && board.link && (board.fake || (h.add(a14::kHdmiTlmm + 0x1000 * a14::kHdmiPin, 0x1000) && h.add(a14::kHdmiPhy, 0x3000) &&
         h.add(a14::kHdmiDp, 0x2000) && h.add(a14::kHdmiClocks, 0x10000) && h.add(a14::kHdmiMdss, 0x90000) && h.add(a14::kHdmiGcc, 0xb0000) &&
         h.add(a14::kHdmiTcsr + 0x15000, 0x1000) && h.add(a14::kPlugPhy, 0x3000) && h.add(a14::kPlugDp, 0x2000)));
    // Before WindowServer starts, which looks for screens once and then waits to be told of changes.
    A14HdmiScreen *screen = go ? publish() : nullptr;
    IOLog("A14 HDMI: mark=%d go=%u screen=%u\n", mark, unsigned(go), unsigned(screen != nullptr));
    bool up = false;
    uint32_t last = 0, upSince = 0;
    a14::PlugWatch watch;
    uint64_t lookedAt = 0;
    uint32_t lookedFrames = 0;
    unsigned failures = 0, waits = 0;
    bool shows = false;
    if (!screen) thread_terminate(current_thread());
    __atomic_store_n(&watching, 1u, __ATOMIC_RELEASE);
    for (uint32_t round = 1;; ++round) {
        IOSleep(250);
        if (__atomic_load_n(&sleepAsked, __ATOMIC_ACQUIRE)) {
            // Nothing is looked at until the Mac is awake again.
            if (up && !board.off) board.sleep();
            if (!up && watch.on) board.unready();
            if (!up) watch = {};
            waits = 0;
            __atomic_store_n(&sleepDone, 1u, __ATOMIC_RELEASE);
            continue;
        }
        if (board.off) {
            // First macOS's own wake, for up to 2 s, so that nothing there waits for the link. Then the screen, which may take a while to answer.
            // One that is gone or another one goes the usual way.
            if (board.dark && waits++ < 8) continue;
            const bool there = board.there(true);
            if (!there && waits++ < 16) continue;
            if (there && board.wake()) {
                if (board.fake) a14_hdmi_test(screen, board.toldWidth, board.toldHeight, board.mode.h_active, board.mode.v_active, frontPixels);
                continue;
            }
            if (there && waits++ < 24) continue;
            disconnect(screen);
            up = false;
            last = 0;
            failures = 0;
            continue;
        }
        if (board.marks) {
            board.take();
            // The USB-C port's goes when there is no screen, or after 12 s with one.
            (void)board.mark((board.trial.on ? board.marks & kFastMark : 0) | ((up ? round - upSince < 48 : watch.on) ? board.marks & kPlugMark : 0));
            board.give();
        }
        if (round == 160 && !board.fake && !board.marks) (void)a14_drive_mark(kMarkAt, 0);      // 40 s on, with or without a screen
        if (round < 80 && !board.fake) continue;                                // after the desktop's own start
        const uint32_t now = board.there(up);
        const bool same = now == last;
        last = now;
        if (!same) continue;
        const bool hdmi = now == kHdmiThere;
        if (!now) failures = 0;
        if (!up && shows) watch.on = false;                 // disconnect() switched it off
        shows = up;
        if (!up && !hdmi) {
            const a14::PlugStep next = watch.due(now, round);
            if (next == a14::kPlugOff) board.unready();
            else if (next == a14::kPlugAsk) {
                up = connect(screen, now, &watch);
                upSince = round;
                if (up) {
                    IOLog("A14 HDMI: a picture through the USB-C port in stage %u, look %u\n", watch.stage, watch.asks);
                    watch.good();
                }
            } else if (next && !board.ready(now, next)) {
                board.unready();
                watch.on = false;
                watch.at = round + 20;
            }
            continue;
        }
        if (!up && watch.on) {                              // the HDMI socket has a screen now
            board.unready();
            watch = {};
        }
        if (!up && failures < 3) {
            up = connect(screen, now, nullptr);
            upSince = round;
            if (!up) IOLog("A14 HDMI: no picture, try %u\n", ++failures);
            if (up && board.fake) test(screen);
        } else if (up && (!now || board.moved(now))) {
            if (board.trial.on) {
                if (board.trial.gone()) board.refuse(board.trial.mode, "the screen went away twice");
                board.trial.on = false;
            }
            disconnect(screen);
            up = false;
        } else if (up && !board.fake && (round % 8 == 0 || board.trial.on)) {
            board.take();
            // A mode with a fast clock is on trial at first. When it does not work, another one stands in for it.
            static uint32_t told;
            const uint32_t frames = board.link->frames(), dry = board.link->ranDry();
            const uint64_t at = mach_absolute_time();
            const bool trying = board.trial.on, bad = board.trial.bad(uint32_t(nsOf(at - lookedAt) / 1000000), frames - lookedFrames, dry, trying ? board.link->errors() : 0);
            lookedAt = at;
            lookedFrames = frames;
            board.underruns += dry & 1;
            if (dry && told < 10) {
                ++told;
                IOLog("A14 HDMI: ran out of pixels, here=%u laptop's panel=%u\n", dry & 1, dry >> 1);
            }
            if (trying && !bad && !board.trial.on)
                IOLog("A14 HDMI: %ux%u@%u works, pictures=%u dry=%u wrong=%u\n", board.trial.mode.h_active, board.trial.mode.v_active, board.trial.mode.refresh_hz,
                      board.trial.frames, board.trial.dry, board.trial.wrong);
            if (bad) {
                board.refuse(board.trial.mode, "no good");
                board.give();
                up = screen->getWorkLoop()->runAction(A14HdmiScreen::standIn, screen) == kIOReturnSuccess;
                if (!up) disconnect(screen);
                continue;
            }
            // Screens drop the link when they go to sleep or change their input.
            const bool alive = board.link->alive();
            if (!alive) {
                board.give();
                board.quiet(false);
                board.take();
                ++board.losses;
                IOLog("A14 HDMI: the link is gone, %u times\n", board.losses);
                if (board.trial.on && board.trial.gone()) {
                    board.refuse(board.trial.mode, "the link went away twice");
                    board.give();
                    up = screen->getWorkLoop()->runAction(A14HdmiScreen::standIn, screen) == kIOReturnSuccess;
                    if (!up) disconnect(screen);
                    continue;
                }
                up = board.losses < 20 && board.start(board.mode, true);
            }
            board.give();
            if (!alive && up) board.loud();
            if (!up) disconnect(screen);
        }
        if (up && round % 240 == 0)
            IOLog("A14 HDMI: pictures=%u copy=%u/%u us gpu=%u missed=%u losses=%u underruns=%u frames=%u\n", board.shown, board.shown ? board.copyUs / board.shown : 0,
                  board.copyMostUs, board.unfinished, board.missed, board.losses, board.underruns, board.fake ? 0 : board.link->frames());
    }
}

}  // namespace

// From YogaBootLog.cpp, at the end of a shutdown or restart that macOS itself does. Such an end says nothing against a screen or a mode that is
// still on trial, so the next start may have both.
extern "C" A14_RARE void a14_hdmi_farewell(void)
{
    __atomic_store_n(&closing, true, __ATOMIC_RELEASE);
    if (!board.fake && board.marks) IOLog("A14 HDMI: shut down in a trial, mark=%d\n", a14_drive_mark(kMarkAt, 0));
}

// From A14Sleep.cpp, with 32 in kern.a14_rest. Before a sleep it comes back when the link is off, or after 3 s. After it, it only says so.
extern "C" A14_RARE void a14_hdmi_sleep(bool sleeping)
{
    if (!sleeping) {
        __atomic_store_n(&sleepAsked, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (!__atomic_load_n(&watching, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&sleepDone, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sleepAsked, 1u, __ATOMIC_RELEASE);
    for (unsigned ms = 0; ms < 3000 && !__atomic_load_n(&sleepDone, __ATOMIC_ACQUIRE); ms += 20) IOSleep(20);
}

// a14-hdmi: 0 off, 1 on (the default), 2 the test in the emulator.
extern "C" void a14_hdmi_probe(void)
{
    unsigned mode = 1;
    PE_parse_boot_argn("a14-hdmi", &mode, sizeof mode);
    thread_t thread = nullptr;
    if (mode && kernel_thread_start(work, reinterpret_cast<void *>(uintptr_t(mode)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
