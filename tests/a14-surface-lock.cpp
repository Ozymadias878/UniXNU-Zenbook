// SPDX-License-Identifier: GPL-2.0-only
// When does a program that locks a picture have to wait for the GPU? g++ -std=c++20 -I package/yoga-usb tests/a14-surface-lock.cpp -o /tmp/t && /tmp/t
#include "A14SurfaceLock.h"
#include <cstdio>
#include <cstdlib>
using a14::SurfaceFence;
using a14::SurfaceWait;
static int checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
static SurfaceFence fence(uint32_t done0, uint32_t done1, uint32_t target0, uint32_t target1, uint32_t epoch = 3, uint32_t flags = 0) {
    return {0, 0, {done0, done1}, {target0, target1}, epoch, 2, flags};
}
int main() {
    {   // nothing under way writes the picture
        SurfaceWait w;
        CHECK(w.look(true, fence(10, 0, 0, 0)) == SurfaceWait::Free);
    }
    {   // a job writes it: wait for that job, not for the ones that come after it
        SurfaceWait w;
        CHECK(w.look(true, fence(10, 0, 12, 0)) == SurfaceWait::Wait && !w.vague);
        CHECK(w.look(true, fence(11, 0, 15, 0)) == SurfaceWait::Wait);
        CHECK(w.look(true, fence(12, 0, 15, 0)) == SurfaceWait::Finished);
    }
    {   // both rings, and a job that does not say what it writes
        SurfaceWait w;
        CHECK(w.look(true, fence(10, 9, 12, 11, 3, 1)) == SurfaceWait::Wait && w.vague);
        CHECK(w.look(true, fence(12, 10, 0, 11)) == SurfaceWait::Wait);
        CHECK(w.look(true, fence(13, 11, 0, 0)) == SurfaceWait::Finished);
    }
    {   // the numbers run over
        SurfaceWait w;
        CHECK(w.look(true, fence(0xfffffffe, 0, 1, 0)) == SurfaceWait::Wait);
        CHECK(w.look(true, fence(0xffffffff, 0, 1, 0)) == SurfaceWait::Wait);
        CHECK(w.look(true, fence(1, 0, 0, 0)) == SurfaceWait::Finished);
    }
    {   // the driver's lock was busy: look again, at first and later
        SurfaceWait w;
        SurfaceFence busy = {};
        busy.state = 1;
        CHECK(w.look(false, busy) == SurfaceWait::Wait && !w.started);
        CHECK(w.look(true, fence(10, 0, 12, 0)) == SurfaceWait::Wait);
        CHECK(w.look(false, busy) == SurfaceWait::Wait);
        CHECK(w.look(true, fence(12, 0, 0, 0)) == SurfaceWait::Finished);
    }
    {   // no GPU, a GPU that failed, or one that was started again: go on
        SurfaceWait w;
        CHECK(w.look(false, {}) == SurfaceWait::Leave);
        SurfaceWait v;
        CHECK(v.look(true, fence(10, 0, 12, 0)) == SurfaceWait::Wait);
        CHECK(v.look(true, fence(10, 0, 12, 0, 4)) == SurfaceWait::Leave);
    }
    {   // why a job is vague, and whether it names the picture all the same
        auto first = [](uint32_t flags) { SurfaceWait w; (void)w.look(true, fence(10, 0, 12, 0, 3, flags)); (void)w.look(true, fence(12, 0, 0, 0)); return w; };
        CHECK(first(1 | 1u << 13).why() == SurfaceWait::Alias && !first(1 | 1u << 13).named());
        CHECK(first(1 | 1u << 14).why() == SurfaceWait::Silent);
        CHECK(first(1 | 1u << 17).why() == SurfaceWait::Many && first(1 | 1u << 12).why() == SurfaceWait::Many);
        CHECK(first(1 | 1u << 13 | 1u << 9).why() == SurfaceWait::Other);
        CHECK(first(0x11 | 1u << 13).named());
        CHECK(first(1 | 1u << 12 | 1u << 15).why() == SurfaceWait::Many);
        CHECK(first(0x20).spared() && !first(1).spared());
    }
    std::printf("Surface lock: %d checks passed\n", checks);
}
