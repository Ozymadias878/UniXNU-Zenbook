// SPDX-License-Identifier: GPL-2.0-only
// A program that reads a picture which the GPU still draws. Before it reads, it calls IOSurfaceLock, and on a Mac that call waits until the
// GPU has finished the picture: Apple's GPU driver attaches a device cache to every IOSurface, and IOSurface::lockSurface asks it to finish.
// Our GPU driver attaches none, so macOS never asked. QuartzCore counts on it (IOSurfaceDataProvider::copy_data locks and copies at once),
// and Photo Booth saved photos whose upper part was still black.
// The kernel's side is patches/xnu/a14-surface-lock.patch, which calls a14_surface_lock before IOSurface's own lock runs.
#pragma once
#include <stdint.h>

namespace a14 {
// What native_adreno_surface_fence says (NativeAdrenoSurfaceFenceInfo in the driver's NativeAdrenoSubmit.h).
struct SurfaceFence {
    uint32_t submitted, retired;
    uint32_t done[2];       // the last job that each ring has finished
    uint32_t target[2];     // the last unfinished job on each ring that may write the picture, 0 for none
    uint32_t epoch;         // counts the GPU's restarts
    uint32_t state;         // 1: the driver's lock was busy
    uint32_t flags;         // 1: a job did not say in full what it writes; 0x10: it names the picture all the same; why, from bit 8 on.
                            // 0x20: a job was left out, because the picture is not on its list (scripts/build-yoga-adreno.py)
};
// Decides, look by look, whether the jobs that were under way at the first look are finished.
struct SurfaceWait {
    enum Answer { Free, Finished, Wait, Leave };
    enum Why { Alias, Silent, Many, Other, kWhys };         // a buffer has two names, no list, a list too long, anything else
    uint32_t target[2] = {}, epoch = 0, flags = 0;
    bool started = false, vague = false;
    Answer look(bool known, const SurfaceFence &f) {
        if (!known) return f.state == 1 ? Wait : Leave;     // off, asleep or failed: nothing will finish
        if (!started) {
            started = true;
            epoch = f.epoch;
            vague = f.flags & 1;
            flags = f.flags;
            for (int r = 0; r < 2; ++r) target[r] = f.target[r];
            return target[0] || target[1] ? Wait : Free;
        }
        if (f.epoch != epoch) return Leave;
        for (int r = 0; r < 2; ++r)
            if (target[r] && int32_t(f.done[r] - target[r]) < 0) return Wait;
        return Finished;
    }
    bool named() const { return flags & 0x10; }
    bool spared() const { return flags & 0x20; }
    Why why() const {
        const uint32_t reasons = flags >> 8 & 0x3ff;
        return reasons == 1u << 5 ? Alias : reasons == 1u << 6 ? Silent : reasons == 1u << 9 || (reasons & ~(1u << 7)) == 1u << 4 ? Many : Other;
    }
};
}

#if defined(KERNEL)
extern "C" {
typedef void (*A14SurfaceLock)(OSObject *client, uint32_t surface, uint32_t options);
extern volatile A14SurfaceLock a14_surface_lock;                                    // called for every lock (XNU's IOUserClient.cpp)
OSObject *native_legacy_surface_client_retain(const OSObject *client, uint32_t id); // IOSurfaceRootUserClient::retainSurfaceClient
bool native_adreno_surface_fence(uint64_t first, uint64_t middle, uint64_t last, a14::SurfaceFence *info);
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail);
struct pmap *get_task_pmap(task_t);
ppnum_t pmap_find_phys(struct pmap *, addr64_t);
}

struct A14SurfaceLocks {
    static constexpr uint32_t kLimitUs = 250000, kVagueLimitUs = 50000, kPollUs = 100, kLines = 48, kSlowUs = 1000, kTried = 256, kWho = 6;
    uint32_t calls, busy, found, unknown, waits, vague, unfinished, mostUs, lines;
    uint32_t whys[a14::SurfaceWait::kWhys], named, spared;
    uint64_t waitedUs;
    const OSMetaClass *kind;
    struct { char name[17]; uint32_t waits, named; } who[kWho];     // the first programs with vague waits

    // The physical page of the picture's first byte, which is also where the GPU's jobs say that they write it.
    static uint64_t page(OSObject *client, uint32_t id) {
        OSObject *surface = native_legacy_surface_client_retain(client, id);
        if (!surface) return 0;
        // IOSurfaceClient::mapInTask keeps the address in the caller's own memory here.
        const uint64_t at = *reinterpret_cast<const uint64_t *>(reinterpret_cast<const uint8_t *>(surface) + 0x50);
        surface->release();
        if (!at) return 0;
        struct pmap *mine = get_task_pmap(current_task());
        ppnum_t number = pmap_find_phys(mine, at);
        char byte;
        if (!number && !copyin(at, &byte, 1)) number = pmap_find_phys(mine, at);
        return uint64_t(number) << PAGE_SHIFT;
    }
    void lock(OSObject *client, uint32_t id, uint32_t options) {
        if (client->getMetaClass() != kind) {
            if (kind || !client->metaCast("IOSurfaceRootUserClient")) return;
            kind = client->getMetaClass();
        }
        ++calls;
        uint32_t submitted = 0, retired = 0, detail[3] = {};
        const bool idle = native_adreno_fences_detail(&submitted, &retired, detail) ? submitted == retired : detail[2] != 1;
        if (idle && calls > kTried) return;                 // the first ones look their picture up in any case, which tests that part
        if (!idle) ++busy;
        const uint64_t first = page(client, id);
        if (!first) ++unknown;
        else ++found;
        if (idle || !first) return;
        const uint64_t since = mach_absolute_time();
        a14::SurfaceWait wait;
        a14::SurfaceWait::Answer answer;
        uint64_t us = 0;
        for (;;) {
            a14::SurfaceFence info = {};
            const bool known = native_adreno_surface_fence(first, 0, 0, &info);
            answer = wait.look(known, info);
            if (answer != a14::SurfaceWait::Wait) break;
            absolutetime_to_nanoseconds(mach_absolute_time() - since, &us);
            us /= 1000;
            if (us >= (wait.vague ? kVagueLimitUs : kLimitUs)) { ++unfinished; break; }
            uint64_t deadline;
            clock_interval_to_deadline(kPollUs, kMicrosecondScale, &deadline);
            assert_wait_deadline(&waits, THREAD_UNINT, deadline);
            thread_block(THREAD_CONTINUE_NULL);
        }
        if (wait.spared()) ++spared;
        if (answer == a14::SurfaceWait::Free || !wait.started) return;
        absolutetime_to_nanoseconds(mach_absolute_time() - since, &us);
        us /= 1000;
        ++waits;
        char name[33] = {};
        proc_selfname(name, sizeof name);
        if (wait.vague) {
            ++vague;
            ++whys[wait.why()];
            named += wait.named();
            name[16] = 0;
            for (auto &w : who) {
                if (!w.name[0]) strlcpy(w.name, name, sizeof w.name);
                if (strncmp(w.name, name, sizeof w.name)) continue;
                ++w.waits;
                w.named += wait.named();
                break;
            }
        }
        waitedUs += us;
        if (us > mostUs) mostUs = uint32_t(us);
        if (us >= kSlowUs && lines < kLines) {
            ++lines;
            IOLog("A14 surface lock: %s waited %llu us for a picture that the GPU still drew, options=%u vague=%u flags=%x%s\n", name,
                  (unsigned long long)us, options, wait.vague, wait.flags, answer == a14::SurfaceWait::Finished ? "" : ", and it was not finished");
        }
    }
    void report() const {
        IOLog("A14 surface lock: %u locks, %u while the GPU worked, %u waited for it (%llu ms, longest %u us), vague=%u found=%u unknown=%u unfinished=%u spared=%u\n",
              calls, busy, waits, (unsigned long long)waitedUs / 1000, mostUs, vague, found, unknown, unfinished, spared);
        if (!vague) return;
        IOLog("A14 surface lock: vague because two names=%u no list=%u too many=%u other=%u, named the picture=%u:", whys[0], whys[1], whys[2], whys[3], named);
        for (const auto &w : who) if (w.waits) IOLog(" %s %u/%u", w.name, w.named, w.waits);
        IOLog("\n");
    }
};
#endif
