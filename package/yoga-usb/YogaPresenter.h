// SPDX-License-Identifier: BSD-2-Clause-Patent
// Puts WindowServer's pictures on the panel without holding WindowServer up. The display driver offers every picture here
// (native_legacy_gpu_offer) and lets WindowServer go on with the next one at once (its early-retire). WindowServer hands a picture over
// when its GPU work is queued, not when it is drawn, so the first of four threads waits for the GPU, and then for a moment when the copy
// does not tear (A14Beam.h). A14Shift.h says by how many pixels the picture is moved to spare the panel. Together they copy the rows from top to bottom to the panel's memory through a write-combined mapping, and
// stretch them when the picture is not the size of the panel. The driver's
// own copy, which stays the fallback, does not wait for the GPU and kept WindowServer waiting for 10 ms at each picture on the A14.
#pragma once
#include "A14Beam.h"
#include "A14Shift.h"

namespace {
// What A14Beam.h needs of the hardware. Boot argument a14-beam: 0 off, 1 the display controller (the default), 2 a pretend one for the
// emulator, which has none.
struct BeamBus {
    static constexpr uint32_t kRow = 1000, kRows = 1250, kFirst = 40, kRefreshNs = 16666667;
    volatile uint32_t *controller = nullptr, *clock = nullptr;
    bool pretend = false;

    static volatile uint32_t *map(uint64_t base, uint64_t size) {
        IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;   // for good
        if (memory) memory->release();
        return map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
    }
    bool open() {
        unsigned mode = 1, test = 0;
        PE_parse_boot_argn("a14-swap-test", &test, sizeof(test));
        PE_parse_boot_argn("a14-beam", &mode, sizeof(mode));
        pretend = mode == 2;
        if (pretend) return true;
        if (mode != 1 || test) return false;
        controller = map(0xae01000, 0x8f000);
        clock = map(0xaf00000, 0x20000);
        return controller && clock;
    }
    uint32_t display(uint32_t reg) {
        if (!pretend) return controller[reg / 4];
        switch (reg) {
            case 0x34000: return 1;
            case 0x34008: return kRow << 16;
            case 0x3400c: return kRow * kRows;
            case 0x3401c: return kRow * kFirst;
            case 0x34024: return kRow * (kFirst + panel.v_height) - 1;
            case 0x340b0: return uint32_t(now() % kRefreshNs * kRows / kRefreshNs);
        }
        return 0;
    }
    void display(uint32_t reg, uint32_t value) { if (!pretend) controller[reg / 4] = value; }
    uint32_t clocks(uint32_t reg) { return pretend ? (reg == 0x9000) << 31 : clock[reg / 4]; }
    uint64_t now() {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns;
    }
    void sleep(uint32_t us) {
        uint64_t deadline;
        clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
        // The usual kind of sleep may end up to a millisecond late, to save power, and that is longer than the time for a fast copy.
        assert_wait_deadline_with_leeway(this, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
        thread_block(THREAD_CONTINUE_NULL);
    }
    void pause(uint32_t us) { IODelay(us); }
    template<class... T> void say(const char *format, T... values) { IOLog(format, values...); }

    // What a later version needs to show a picture where it is, without a copy: the layers in use, and whether the controller's addresses
    // are those of the memory (its stream is 0x1c00 at the system's IOMMU).
    void report() {
        if (pretend) return;
        static constexpr uint32_t layers[] = {0x4000, 0x6000, 0x8000, 0xa000, 0x24000, 0x26000, 0x28000, 0x2a000, 0x2c000, 0x2e000};
        for (uint32_t at : layers) {
            const uint32_t size = display(at), address = display(at + 0x14);
            if (size && address) IOLog("A14 beam: layer %x size=%x at=%x address=%x stride=%x format=%x\n", at, size, display(at + 0x10), address,
                                       display(at + 0x24), display(at + 0x30));
        }
        IOLog("A14 beam: panel memory at %lx\n", panel.v_baseAddr);
        volatile uint32_t *mmu = map(0x15000000, 0x100000);
        if (!mmu) return;
        const uint32_t streams = mmu[0x20 / 4] & 0xff, sizes = mmu[0x24 / 4];
        for (uint32_t i = 0; i < streams; ++i) {
            const uint32_t match = mmu[(0x800 + i * 4) / 4];
            if (!(match >> 31) || ((match ^ 0x1c00) & ~(match >> 16) & 0x7fff)) continue;
            const uint32_t to = mmu[(0xc00 + i * 4) / 4], page = sizes >> 31 ? 0x10000 : 0x1000;
            const uint64_t bank = (uint64_t(2) << (sizes >> 28 & 7)) * page + uint64_t(to & 0xff) * page;
            IOLog("A14 beam: IOMMU stream %u match=%x to=%x\n", i, match, to);
            if (!(to >> 16 & 3) && bank + 0x40 <= 0x100000)
                IOLog("A14 beam: IOMMU bank %llx control=%x table=%x%08x format=%x\n", bank, mmu[bank / 4], mmu[bank / 4 + 9],
                      mmu[bank / 4 + 8], mmu[bank / 4 + 12]);
        }
    }
};
// Nobody runs constructors for this file, so the compiler has to fill them in.
__attribute__((require_constant_initialization)) BeamBus beamBus;
__attribute__((require_constant_initialization)) a14::Beam<BeamBus> beam{beamBus};

struct YogaPresenter {
    static constexpr unsigned kBands = 4, kViews = 4;
    static constexpr uint32_t kBgrx8 = 1;   // the one format of an offer, also for IOSurface 'b3a8' (scripts/build-yoga-display.py)
    static constexpr uint32_t kGpuPollUs = 200, kGpuLimitUs = 100000;
    // WindowServer draws into the same few surfaces in turn, so their mappings are kept.
    struct View { IOMemoryDescriptor *memory; IOMemoryMap *map; uint32_t used; } views[kViews];
    IOLock *lock;
    uint8_t *to;
    uint64_t *lines;   // what a14::Fit::draw needs, for each thread
    // The picture in hand: its display (null when there is none) and pixels, which do not change until it is on the panel.
    void *display;
    const uint8_t *from;
    uint64_t stride;
    a14::Fit fit;
    uint32_t generation, running, clock;
    uint32_t next, place;   // the first row that nobody copies yet; where the panel was when the copy began
    uint64_t begin;
    bool failed;
    // For the log: pictures shown, time waited for the GPU, and pictures shown although the GPU was not done.
    uint32_t shown, gpuUs, gpuMostUs, unfinished;
    a14::Shift shift;
    uint32_t blanks, shiftMostUs;   // black screens before the last picture; the longest look at a picture

    static size_t lineBytes() { return 2 * sizeof(uint64_t) * size_t(panel.v_width); }
    static uint32_t microseconds(uint64_t ticks) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(ticks, &ns);
        return uint32_t(ns / 1000);
    }
    bool start() {
        if (to) return true;
        if (failed) return false;
        failed = true;
        IODeviceMemory *memory = IODeviceMemory::withRange(panel.v_baseAddr, uint64_t(panel.v_rowBytes) * panel.v_height);
        IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (memory) memory->release();
        if (!lock) lock = IOLockAlloc();
        if (!lines) lines = static_cast<uint64_t *>(IOMallocData(kBands * lineBytes()));
        if (!map || !lock || !lines) { if (map) map->release(); return false; }
        unsigned started = 0;
        for (; started < kBands; ++started) {
            thread_t thread;
            if (kernel_thread_start(work, reinterpret_cast<void *>(uintptr_t(started)), &thread) != KERN_SUCCESS) break;
            thread_deallocate(thread);
        }
        IOLog("Yoga FB: presenter threads=%u\n", started);
        if (started < kBands) { map->release(); return false; }
        // Boot argument a14-shift: 0 off, 1 on (the default), 2 at every chance, for the display test.
        unsigned mode = 1;
        PE_parse_boot_argn("a14-shift", &mode, sizeof(mode));
        if (mode == 2) shift.every = 0;
        if (mode) shift.seen = static_cast<uint32_t *>(IOMallocData(sizeof(uint32_t) * a14::Shift::kSamples));
        failed = false;
        to = reinterpret_cast<uint8_t *>(map->getVirtualAddress());   // for the life of the kernel
        return true;
    }
    const uint8_t *view(IOMemoryDescriptor *memory, uint64_t bytes) {
        View *pick = &views[0];
        for (View &v : views) {
            if (v.memory == memory) { v.used = ++clock; return reinterpret_cast<const uint8_t *>(v.map->getVirtualAddress()); }
            if (!v.memory || (pick->memory && v.used < pick->used)) pick = &v;
        }
        IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!map || !map->getVirtualAddress() || map->getLength() < bytes) { if (map) map->release(); return nullptr; }
        if (pick->map) pick->map->release();
        if (pick->memory) pick->memory->release();
        memory->retain();
        *pick = {memory, map, ++clock};
        return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    }
    // Called with the display's gate closed, and never again before native_legacy_gpu_complete, unless the family gave up on the swap.
    bool offer(void *owner, IOMemoryDescriptor *memory, uint64_t sourceStride, const a14::Fit &f) {
        const uint32_t rows = f.from.y + f.from.height;
        if (!memory || f.width != panel.v_width || f.height != panel.v_height || !f.valid(sourceStride / 4, rows) || !start()) return false;
        IOLockLock(lock);
        const uint8_t *source = display ? nullptr : view(memory, sourceStride * rows);
        if (source) {
            from = source;
            stride = sourceStride;
            fit = f;
            display = owner;
            IOLockWakeup(lock, &display, false);
        }
        IOLockUnlock(lock);
        return source != nullptr;
    }
    // Waits until the GPU has done all that was queued when the picture came.
    void waitForGpu() {
        const uint64_t since = mach_absolute_time();
        uint32_t target = 0, submitted = 0, retired = 0, detail[3] = {}, us = 0;
        for (bool known = false;; us = microseconds(mach_absolute_time() - since)) {
            if (native_adreno_fences_detail(&submitted, &retired, detail)) {
                if (!known) target = submitted;
                known = true;
                if (int32_t(retired - target) >= 0) break;
            } else if (detail[2] != 1) return;   // the GPU is off or has failed; 1 is a busy lock
            if (us >= kGpuLimitUs) { ++unfinished; break; }
            uint64_t deadline;
            clock_interval_to_deadline(kGpuPollUs, kMicrosecondScale, &deadline);
            IOLockLock(lock);
            IOLockSleepDeadline(lock, &unfinished, deadline, THREAD_UNINT);
            IOLockUnlock(lock);
        }
        gpuUs += us;
        if (us > gpuMostUs) gpuMostUs = us;
    }
    // Moves the picture in hand, if that is due and would not be seen. The other threads wait.
    void move() {
        const uint32_t black = native_legacy_swapstat[8];
        const bool dark = black != blanks;
        blanks = black;
        const uint64_t since = mach_absolute_time(), planned = shift.next;
        uint64_t now = 0;
        absolutetime_to_nanoseconds(since, &now);
        if (!shift.due(now)) { shift.known = false; return; }
        const bool moved = shift.picture(now, dark, from, stride, fit, [](const uint8_t *row, uint32_t bytes) {
            flush_dcache64((addr64_t)row, bytes, false);
        });
        const uint32_t us = microseconds(mach_absolute_time() - since);
        if (us > shiftMostUs) shiftMostUs = us;
        if (moved)
            IOLog("A14 shift: %d,%d waited %llu s, dark=%u changed=%u of %u, before at most %u, a look takes up to %u us\n", shift.x, shift.y,
                  planned ? (now - planned) / 1000000000 : 0ULL, unsigned(dark), shift.changed, a14::Shift::kSamples, shift.most, shiftMostUs);
        if (moved) shift.most = 0;
    }
    // Copies rows until there are none left. The threads take turns, so that the picture grows from the top.
    void rows(unsigned index) {
        const uint32_t step = fit.whole() ? 16 : 32;
        for (;;) {
            const uint32_t first = __atomic_fetch_add(&next, step, __ATOMIC_RELAXED);
            if (first >= fit.height) break;
            copy(index, first, first + step < fit.height ? first + step : fit.height);
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void copy(unsigned index, uint32_t first, uint32_t last) {
        const int32_t right = shift.x, down = shift.y;
        uint32_t begin, end;
        fit.reads(a14::Shift::source(first, down, fit.height), a14::Shift::source(last - 1, down, fit.height) + 1, begin, end);
        // The GPU wrote the picture: drop what the caches hold of an older one.
        if (end > begin) flush_dcache64((addr64_t)(from + begin * stride), unsigned((end - begin) * stride), false);
        if (fit.whole()) {
            const uint32_t gap = right > 0 ? right : 0, skip = right < 0 ? -right : 0, width = fit.width - gap - skip;
            for (uint32_t row = first; row < last; ++row) {
                auto *out = reinterpret_cast<uint32_t *>(to + uint64_t(row) * panel.v_rowBytes);
                auto *in = reinterpret_cast<const uint32_t *>(from + a14::Shift::source(row, down, fit.height) * stride);
                memcpy(out + gap, in + skip, 4ULL * width);
                for (uint32_t x = 0; x < gap; ++x) out[x] = in[0];
                for (uint32_t x = fit.width - skip; x < fit.width; ++x) out[x] = in[fit.width - 1];
            }
        } else fit.draw(to, panel.v_rowBytes, from, stride, first, last, lines + index * lineBytes() / sizeof(uint64_t), right, down);
    }
    static void work(void *index, wait_result_t);
};
YogaPresenter presenter;

void YogaPresenter::work(void *argument, wait_result_t) {
    YogaPresenter &p = presenter;
    const unsigned index = unsigned(reinterpret_cast<uintptr_t>(argument));
    if (!index && beamBus.open() && beam.find(uint32_t(panel.v_height))) beamBus.report();
    for (uint32_t seen = 0;;) {
        IOLockLock(p.lock);
        if (!index) {
            while (!p.display || p.running) IOLockSleep(p.lock, &p.display, THREAD_UNINT);
            IOLockUnlock(p.lock);
            p.waitForGpu();
            p.move();
            p.place = beam.wait();
            IOLockLock(p.lock);
            p.next = 0;
            p.begin = mach_absolute_time();
            p.running = kBands;
            ++p.generation;
            IOLockWakeup(p.lock, &p.generation, false);
        } else while (p.generation == seen) IOLockSleep(p.lock, &p.generation, THREAD_UNINT);
        seen = p.generation;
        IOLockUnlock(p.lock);
        p.rows(index);
        IOLockLock(p.lock);
        void *owner = nullptr;
        if (!--p.running) {
            owner = p.display;
            p.display = nullptr;
            ++p.shown;
            const uint64_t ticks = mach_absolute_time() - p.begin;
            beam.copied(p.place, microseconds(ticks));
            native_legacy_copy_timing_observed(ticks, 4ULL * p.fit.width * p.fit.height);
        }
        IOLockUnlock(p.lock);
        if (owner) native_legacy_gpu_complete(owner, 0);   // may offer the next picture before it returns
    }
}
}
