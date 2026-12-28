// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board lifecycle for UniXNU GopFramebuffer on macOS 26C5035r.
// Based on UniXNU-sheng LegacyDisplayProbe.cpp, without the SM8550 DPU.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <sys/proc.h>
#include <kern/thread.h>

namespace {
IOService *pending, *started;
bool initialized;
PE_Video panel;
unsigned offered, retired, copied, rejected, faults, clients, stage, lastHz;
unsigned opens, validated, invalidSurfaces, powerEvents, vsyncs, missed;
unsigned lastPower = UINT32_MAX;
unsigned copyLast, copyMost;
bool valid(const PE_Video &v) {
    return v.v_baseAddr && v.v_width && v.v_height && v.v_depth == 32 &&
           !v.v_rotate && v.v_width <= 16384 && v.v_height <= 16384 &&
           v.v_rowBytes >= 4 * v.v_width && v.v_rowBytes <= 131072 &&
           v.v_baseAddr <= UINT64_MAX - uint64_t(v.v_rowBytes) * v.v_height;
}
unsigned count(unsigned &counter) { return __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED); }
unsigned sample(const unsigned &counter) { return __atomic_load_n(&counter, __ATOMIC_RELAXED); }
}

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern volatile int native_iogpu_load_status;
extern void yoga_software_aes_probe(void);
extern void sheng_ethernet_probe(void);
extern void a14_wifi_probe(void);
extern void a14_bluetooth_probe(void);
extern void a14_camera_probe(void);
extern void a14_video_probe(void);
extern void a14_input_probe(void);
extern void a14_backlight_probe(void);
extern void a14_sleep_probe(void);
extern void a14_heat_probe(void);
extern void a14_cpu_power_probe(void);
extern void a14_audio_probe(void);
extern void a14_battery_probe(void);
extern void a14_ports_probe(void);
extern void a14_hdmi_probe(void);
extern void a14_nvme_probe(void);
extern int yoga_read_file(const char *path, off_t offset, char *out, int bytes);
extern int yoga_window_server_pid(void);
extern uint64_t xhci_now_us(void);
extern void yoga_gui_calls_report(void);
extern void yoga_user_stacks(int pid, unsigned limit);
extern int yoga_desktop_pids[2];     // of the Dock and the Finder
extern uint32_t a14_pad_presses;     // of the touchpad's button
extern volatile uint32_t native_legacy_swapstat[16];
extern volatile uint64_t native_legacy_swap_timeouts;
extern const unsigned native_legacy_request_layout[6];   // rectangles, layer masks, options, size, surfaces
OSObject *native_legacy_surface_create(OSObject *, void *, OSDictionary *);
IOReturn native_legacy_surface_allocate(OSObject *);
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
void yoga_display_report(void);
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes);
void native_legacy_gpu_complete(void *display, int status);
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail);
}

#include "YogaPresenter.h"
#include "A14SurfaceLock.h"

static A14SurfaceLocks surfaceLocks;
static void surfaceLock(OSObject *client, uint32_t surface, uint32_t options) { surfaceLocks.lock(client, surface, options); }

#include "YogaSwapTest.h"

extern "C" {

// Follow the GUI until it presents: the calls it makes, the Metal driver's own
// error lines, and where WindowServer's threads wait. It has its own thread
// because reading the error file may wait for storage.
static void yoga_gui_watch(void *, wait_result_t) {
    static char text[4097];
    off_t at = 0;
    unsigned dumps = 0, budget = 96 * 1024, presses = 0, pressDumps = 0;
    for (unsigned round = 1;; ++round) {
        IOSleep(5000);
        const int pid = yoga_window_server_pid();
        if (!pid) continue; // Also means the root and Data volumes are mounted.
        int got = budget ? yoga_read_file("/private/var/tmp/NativeAdrenoMetal.cache/nmv2-err.log",
                                          at, text, 4096) : 0;
        if (got > 0) {
            text[got] = 0;
            int used = 0;
            for (int i = 0; i < got; ++i) {
                if (text[i] != '\n') continue;
                text[i] = 0;
                IOLog("%.400s\n", text + used);
                used = i + 1;
            }
            if (!used && got == 4096) used = got;
            at += used;
            budget = budget > unsigned(used) ? budget - unsigned(used) : 0;
        }
        if (round % 4 == 0 && round <= 120) yoga_gui_calls_report();
        const bool stuck = !sample(validated);
        if (dumps < 10 && (stuck ? round % 4 == 0 : round % 24 == 0)) {
            ++dumps;
            yoga_user_stacks(pid, 24);
        }
        // What the Dock and the Finder do after a click: one that hangs is not waiting for a message.
        const uint32_t pressed = __atomic_load_n(&a14_pad_presses, __ATOMIC_RELAXED);
        if (pressed != presses && pressDumps < 8) {
            ++pressDumps;
            presses = pressed;
            IOLog("Yoga desktop: presses=%u, the Dock and the Finder:\n", pressed);
            for (const int &app : yoga_desktop_pids) {
                const int appPid = __atomic_load_n(&app, __ATOMIC_RELAXED);
                if (appPid) yoga_user_stacks(appPid, 2);
            }
        }
    }
}
void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
IOService *native_legacy_display_allocate(void);

void native_legacy_display_probe(void) {
    if (initialized) return;
    initialized = true;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { IOLog("Yoga FB: no loader context\n"); return; }
    native_legacy_display_static_init();
    auto rc = OSMetaClass::postModLoad(handle);
    if (rc || PE_current_console(&panel) || !valid(panel)) {
        IOLog("Yoga FB: registration=%x or unsupported GOP\n", (unsigned)rc);
        return;
    }
    IOService *display = native_legacy_display_allocate();
    if (!display || !display->metaCast("IOMobileFramebufferLegacy") ||
        !display->metaCast("IOMobileFramebuffer") || !display->init()) {
        if (display) display->release();
        IOLog("Yoga FB: display init failed\n");
        return;
    }
    pending = display;
    IOLog("Yoga FB: pending %ux%u stride=%u\n", (unsigned)panel.v_width,
          (unsigned)panel.v_height, (unsigned)panel.v_rowBytes);
}

void native_legacy_display_late_probe(void) {
    IOService *display = pending;
    if (!display) { IOLog("Yoga FB: no pending display at IOBSD\n"); return; }
    pending = nullptr;
    auto rc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    auto *match = IOService::serviceMatching("IOSurfaceRoot");
    auto *root = match ? IOService::waitForMatchingService(match, 60000000000ULL) : nullptr;
    if (match) match->release();
    PE_Video v = {};
    if (rc || !root || PE_current_console(&v) || !valid(v) ||
        panel.v_baseAddr != v.v_baseAddr || panel.v_rowBytes != v.v_rowBytes ||
        panel.v_width != v.v_width || panel.v_height != v.v_height) {
        IOLog("Yoga FB: check IOSurface=%x root=%u and GOP handoff\n", (unsigned)rc, unsigned(root != nullptr));
        if (root) root->release();
        display->release();
        return;
    }
    root->release();
    // Report stock IOGPUFamily load status (AppleDisplayManager is not in the
    // 26C5035r prelinked closure; never manufacture a synthetic manager).
    IOLog("Yoga panel: IOGPUFamily load=%x\n", (unsigned)native_iogpu_load_status);
    auto *parent = IOService::getResourceService();
    auto *tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    auto *nub = new IOService;
    auto *mem = IODeviceMemory::withRange(v.v_baseAddr, uint64_t(v.v_rowBytes) * v.v_height);
    auto *array = OSArray::withCapacity(1);
    const char type[] = "display-subsystem";
    auto *data = OSData::withBytes(type, sizeof(type));
    bool attached = false, running = false, dt = false, matched = false, linked = false;
    if (parent && tree && nub && mem && array && data && nub->init() &&
        array->setObject(mem) && nub->setProperty("device_type", data)) {
        nub->setDeviceMemory(array);
        nub->setName("NativeGOPFramebuffer");
        if (v.v_width == 1920 && v.v_height <= 1200 && v.v_height >= 1190) {
            uint32_t dpi = 162; // 14.0 inch panel; its GOP mode reports 1197 of the 1200 rows
            nub->setProperty("dot-pitch", &dpi, sizeof(dpi));
        }
        attached = nub->attach(parent);
        running = attached && nub->start(parent);
        if (running) {
            nub->setName("gop-display", gIODTPlane);
            dt = nub->attachToParent(tree, gIODTPlane);
            SInt32 score = 0;
            matched = dt && display->probe(nub, &score) == display;
            linked = matched && display->attach(nub);
        }
    }
    const bool running_display = linked && display->start(nub);
    if (running_display) {
        started = display;
        a14_surface_lock = surfaceLock;
        // Publish the fully attached DT provider for catalogue matching.
        nub->registerService();
    }
    thread_t watch;
    if (kernel_thread_start(yoga_gui_watch, nullptr, &watch) == KERN_SUCCESS) thread_deallocate(watch);
    unsigned test = 0;
    if (started && PE_parse_boot_argn("a14-swap-test", &test, sizeof(test)) && test == 1 &&
        kernel_thread_start(yoga_swap_test, nullptr, &watch) == KERN_SUCCESS)
        thread_deallocate(watch);
    IOLog("Yoga FB: IOSurface ready nub=%u dt=%u match=%u start=%u\n",
          unsigned(running), unsigned(dt), unsigned(matched), unsigned(running_display));
    if (!running_display) {
        if (linked) display->detach(nub);
        if (dt) nub->detachFromParent(tree, gIODTPlane);
        if (running) nub->stop(parent);
        if (attached) nub->detach(parent);
        display->release();
        if (nub) nub->release();
    }
    if (tree) tree->release();
    if (mem) mem->release();
    if (array) array->release();
    if (data) data->release();
    // Unblock AppleImage4 (/defaults expert lock) and IOTimeSyncFamily/clocksyncd (WindowServer).
    yoga_software_aes_probe();
    sheng_ethernet_probe();
    a14_input_probe();
    a14_backlight_probe();
    a14_sleep_probe();
    a14_heat_probe();
    a14_cpu_power_probe();
    a14_audio_probe();
    a14_battery_probe();
    a14_ports_probe();
    a14_hdmi_probe();
    a14_nvme_probe();
    a14_wifi_probe();
    a14_bluetooth_probe();
    a14_camera_probe();
    a14_video_probe();
}

bool native_legacy_gop_mapping_observed(IOService *, IOMemoryMap *map, uint32_t w, uint32_t h) {
    return map && w == panel.v_width && h == panel.v_height &&
        map->getPhysicalAddress() == panel.v_baseAddr && map->getVirtualAddress() &&
        map->getLength() == uint64_t(panel.v_rowBytes) * h;
}
bool native_legacy_prepare_scanout(void) {
    return !ml_at_interrupt_context() && ml_get_interrupts_enabled();
}
bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *mem, uint64_t stride,
                             uint32_t w, uint32_t h, uint32_t fmt) {
    const bool taken = fmt == YogaPresenter::kBgrx8 && presenter.offer(display, mem, stride, {{0, 0, w, h}, {0, 0, w, h}, w, h});
    if (count(offered) == 1)
        IOLog("Yoga FB: first picture %ux%u fmt=%x stride=%llu bytes=%llu presenter=%u\n",
              w, h, fmt, stride, mem ? (uint64_t)mem->getLength() : 0ULL, unsigned(taken));
    return taken;
}
// WindowServer starts its pictures by the time at which the panel showed the last one, and without that by a timer of its own that has
// nothing to do with the panel. The driver lets a picture go when the presenter takes it, so it tells when this refresh began.
uint64_t a14_refresh_began(void) {
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime(beam.refreshBegan(), &ticks);
    return ticks;
}
// The same for a picture that does not fit the panel, which is what a scaled display mode gives.
bool a14_scaled_offer(void *display, IOMemoryDescriptor *mem, uint64_t stride, const a14::Fit &fit) {
    const bool taken = presenter.offer(display, mem, stride, fit);
    count(offered);
    static a14::Fit last;
    if (memcmp(&last, &fit, sizeof(fit))) {
        last = fit;
        IOLog("Yoga FB: scaled %ux%u at %u,%u stride=%llu to %ux%u at %u,%u presenter=%u\n", fit.from.width, fit.from.height, fit.from.x,
              fit.from.y, stride, fit.to.width, fit.to.height, fit.to.x, fit.to.y, unsigned(taken));
    }
    return taken;
}
bool a14_scaled_copy(uint8_t *out, uint64_t outStride, const uint8_t *in, uint64_t inStride, const a14::Fit &fit) {
    const size_t bytes = 2 * sizeof(uint64_t) * size_t(fit.width);
    auto *lines = static_cast<uint64_t *>(IOMallocData(bytes));
    if (!lines) return false;
    fit.draw(out, outStride, in, inStride, 0, fit.height, lines, presenter.shift.x, presenter.shift.y);
    IOFreeData(lines, bytes);
    return true;
}
void native_legacy_transfer_observed(IOReturn rc, const void *, uint64_t bytes) {
    if (rc || !bytes) {
        if (count(faults) <= 3) IOLog("Yoga FB: transfer=%x bytes=%llu\n", (unsigned)rc, bytes);
    } else if (count(copied) == 1) IOLog("Yoga FB: first GOP copy bytes=%llu\n", bytes);
}
void native_legacy_registration_observed(IOService *) { IOLog("Yoga FB: registered\n"); }
void native_legacy_swap_stage(unsigned s) { __atomic_store_n(&stage, s, __ATOMIC_RELAXED); }
void native_legacy_client_enter(task_t, uint32_t type) {
    if (count(opens) <= 12)
        IOLog("Yoga FB: request pid=%d type=%u\n", (int)proc_selfpid(), (unsigned)type);
}
void native_legacy_client_observed(IOReturn rc, IOUserClient *) {
    if (!rc) count(clients);
    if (sample(opens) <= 12) IOLog("Yoga FB: open=%x pid=%d\n", (unsigned)rc, (int)proc_selfpid());
}
void native_legacy_pm_observed(unsigned event, IOReturn rc, unsigned long ordinal) {
    if (event == 4 && !rc) __atomic_store_n(&lastPower, (unsigned)ordinal, __ATOMIC_RELAXED);
    if (count(powerEvents) <= 8)
        IOLog("Yoga FB: pm event=%u ordinal=%lu result=%x\n", event, ordinal, (unsigned)rc);
}
void native_legacy_frame_observed(unsigned,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t) {}
void native_legacy_frame_colors_observed(const uint32_t *,const uint64_t *,uint64_t) {}
void native_legacy_swap_validation_observed(bool ok,unsigned why,const void *request,const void *) {
    if (ok) { count(validated); return; }
    // The screen stands still while this goes on, so say what was asked for.
    const uint32_t n = count(rejected);
    if (n > 3 && n % 600) return;
    a14::Rect from = {}, to = {};
    uint32_t masks[3] = {}, options[3] = {};
    if (request) {
        const auto *bytes = static_cast<const uint8_t *>(request);
        memcpy(&from, bytes + native_legacy_request_layout[0], sizeof(from));
        memcpy(&to, bytes + native_legacy_request_layout[1], sizeof(to));
        memcpy(masks, bytes + native_legacy_request_layout[2], sizeof(masks));
        memcpy(options, bytes + native_legacy_request_layout[3], sizeof(options));
    }
    IOLog("Yoga FB: rejected swap %u reason=%u from=%u,%u %ux%u to=%u,%u %ux%u layers=%x/%x/%x options=%x/%x/%x\n", n, why, from.x, from.y,
          from.width, from.height, to.x, to.y, to.width, to.height, masks[0], masks[1], masks[2], options[0], options[1], options[2]);
}
void a14_swap_options(uint32_t a, uint32_t b, uint32_t c) {
    static uint32_t last[3];
    if (last[0] == a && last[1] == b && last[2] == c) return;
    last[0] = a; last[1] = b; last[2] = c;
    IOLog("Yoga FB: swap options=%x/%x/%x ignored\n", a, b, c);
}
void native_legacy_surface_rejected(uint64_t w, uint64_t h, uint32_t fmt, uint32_t planes,
                                    uint64_t stride, uint64_t allocation, uint64_t bytes) {
    if (count(invalidSurfaces) <= 3)
        IOLog("Yoga FB: rejected surface %llux%llu fmt=%x planes=%u stride=%llu allocation=%llu bytes=%llu\n",
              w, h, fmt, planes, stride, allocation, bytes);
}
void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t) {
    uint64_t hz;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const unsigned us = hz ? unsigned(ticks * 1000000 / hz) : 0;
    __atomic_store_n(&copyLast, us, __ATOMIC_RELAXED);
    if (us > sample(copyMost)) __atomic_store_n(&copyMost, us, __ATOMIC_RELAXED);
}
void native_legacy_retirement_observed(IOService *) { count(retired); }
void native_legacy_gpu_fallback_observed(int) { count(faults); }
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if (event == 1) count(vsyncs);
    if (event == 3) count(missed);
    __atomic_store_n(&lastHz,hz,__ATOMIC_RELAXED);
}
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot,void *,void *) {
    panic("Yoga FB: unsupported Legacy slot %u", slot);
}
// Live Adreno740 (libAdreno740.a) provides native_adreno_fences*, display watch,
// and native_gpu_trace_* hooks. GPU direct-scanout handoff stays disabled until
// NativeGOPPresenter + AdrenoMetal userland bundle arrive in the next round.
IOReturn native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t) {
    return kIOReturnUnsupported;
}
IOMemoryDescriptor *native_gop_handoff_memory(void) { return nullptr; }
void yoga_display_report(void) {
    IOLog("Yoga FB: clients=%u offers=%u copies=%u retired=%u rejected=%u errors=%u stage=%u hz=%u\n",
          sample(clients),sample(offered),sample(copied),sample(retired),sample(rejected),sample(faults),sample(stage),sample(lastHz));
    IOLog("Yoga FB: requests=%u power=%u vsync=%u late=%u validated=%u invalidSurfaces=%u\n",
          sample(opens),sample(lastPower),sample(vsyncs),sample(missed),sample(validated),sample(invalidSurfaces));
    const volatile uint32_t *s = native_legacy_swapstat;
    IOLog("Yoga FB: swaps valid=%u kicks=%u busy=%u notready=%u nohead=%u fences=%u copy=%u blank=%u retired=%u depth=%u timeouts=%llu copy_us=%u/%u\n",
          s[0], s[1], s[2], s[3], s[4], s[6], s[7], s[8], s[11], s[15],
          (unsigned long long)native_legacy_swap_timeouts, sample(copyLast), sample(copyMost));
    static uint64_t lastUs;
    static uint32_t lastPictures, lastShown, lastWaitUs;
    const uint64_t now = xhci_now_us();
    const uint32_t pictures = s[11], shown = sample(presenter.shown), waitUs = sample(presenter.gpuUs);
    if (lastUs && now != lastUs)
        IOLog("Yoga FB rate: pictures/s=%llu presenter=%u gpu_wait_us=%u longest=%u unfinished=%u\n",
              uint64_t(pictures - lastPictures) * 1000000 / (now - lastUs), shown - lastShown,
              shown != lastShown ? (waitUs - lastWaitUs) / (shown - lastShown) : 0, sample(presenter.gpuMostUs),
              sample(presenter.unfinished));
    surfaceLocks.report();
    IOLog("A14 beam: on=%u pictures=%u waited_ms=%u missed=%u early=%u late=%u copies take %u to %u us, a sleep up to %u us late\n", unsigned(beam.on), sample(beam.waits),
          sample(beam.waitedUs) / 1000, sample(beam.missed), sample(beam.early), sample(beam.late), sample(beam.leastUs), sample(beam.mostUs), sample(beam.oversleptUs));
    IOLog("A14 beam: pictures came in the quarters of a refresh %u %u %u %u, twice in one=%u\n", sample(beam.came[0]), sample(beam.came[1]),
          sample(beam.came[2]), sample(beam.came[3]), sample(beam.again));
    lastUs = now;
    lastPictures = pictures;
    lastShown = shown;
    lastWaitUs = waitUs;
    if (!started) return;
    // IOMobileFramebufferLegacy: the three queue heads, then its requested, powered and enabled states. With
    // requested=0 swap_submit returns success and drops the swap.
    const auto *raw = reinterpret_cast<const uint8_t *>(started);
    uint64_t queue[4];
    uint32_t state[3];
    memcpy(queue, raw + 0x2000, sizeof(queue));
    memcpy(state, raw + 0x21cc, sizeof(state));
    IOLog("Yoga FB: state requested=%u powered=%u enabled=%u current=%u next=%u waiting=%u pm=%u root=%u\n",
          state[0], state[1], state[2], queue[0] != 0, queue[1] != 0, queue[3] != 0,
          (unsigned)started->getPowerState(), (unsigned)IOService::getPMRootDomain()->getPowerState());
}
}
