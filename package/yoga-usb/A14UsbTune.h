// SPDX-License-Identifier: BSD-2-Clause-Patent
// Finds the settings with which the USB controller reads fastest. The firmware leaves the controller, its clock and its path to memory as
// it needed them itself, and with that a 64 KB read took 2 ms where Windows needs 0.46 ms on the same drive (a14-usb-23): about one burst
// of 4 packets in each 125 us. Linux asks for a faster bus (SN4) and a 200 MHz clock. The other steps are registers of the DWC3 block that
// limit bursts (Linux v6.18, drivers/usb/dwc3/core.h).
// Each step is measured with reads from the root image. A setting that does not help goes back, and so do all of them when the controller
// has to be restarted. Bus is the hardware, or a model in tests/a14-usb-tune.cpp:
//   uint32_t core(reg), void core(reg, value)     the controller's registers
//   bool read(kilobytes, us)                      one read of the next part of the image, and how long the drive's data took
//   bool vote(), bool clock()                     bus speed and controller clock; false when there is nothing to change
//   void say(format, ...)
#pragma once
#include <stdint.h>

// The kernel has hardly any room for code, and this runs once.
#ifdef __clang__
#define A14_USB_SMALL __attribute__((noinline, cold, minsize))
#else
#define A14_USB_SMALL __attribute__((noinline))
#endif

namespace A14UsbTune {

enum : uint32_t {
    kBurst0 = 0xc100, kBurst1 = 0xc104, kTxThreshold = 0xc108, kRxThreshold = 0xc10c, kControl = 0xc110, kUser1 = 0xc11c, kIdentity = 0xc120,
    kUser = 0xc12c, kUser2 = 0xc19c, kPipe = 0xc2c0, kTxFifo = 0xc300, kRxFifo = 0xc380,
};
constexpr uint32_t kChanged[] = {kBurst0, kBurst1, kRxThreshold, kUser1, kPipe};
constexpr unsigned kChangedCount = sizeof(kChanged) / sizeof(kChanged[0]);

struct Speed {
    uint32_t least, average, most;    // us per 64 KB
    bool valid() const { return average != 0; }
};

template<class Bus>
class Tuner {
    Bus &bus;
    uint32_t first[kChangedCount] = {};
    bool restarted = false;

    A14_USB_SMALL Speed measure(uint32_t kilobytes, unsigned count) {
        Speed s{UINT32_MAX, 0, 0};
        uint64_t sum = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t us = 0;
            if (!bus.read(kilobytes, us)) return {};
            sum += us;
            if (us < s.least) s.least = us;
            if (us > s.most) s.most = us;
        }
        s.average = uint32_t(sum / count);
        if (!s.average) s.average = 1;
        return s;
    }

    A14_USB_SMALL void report(const char *name, const Speed &s, const char *outcome) {
        // Bytes in a microsecond are megabytes in a second.
        bus.say("A14 USB speed: %s: 64 KB in %u us (%u to %u), %u MB/s%s\n", name, s.average, s.least, s.most, 65536 / s.average, outcome);
    }

    struct Step {
        const char *name;
        uint32_t reg, clear, set, flip;
    };

    // Changes one register. Keeps that when reads are at least a twentieth faster.
    A14_USB_SMALL void attempt(const Step &step, Speed &best) {
        if (restarted) return;
        const uint32_t before = bus.core(step.reg);
        bus.core(step.reg, ((before & ~step.clear) | step.set) ^ step.flip);
        if (bus.core(step.reg) == before) {
            bus.say("A14 USB speed: %s: already so\n", step.name);
            return;
        }
        const Speed now = measure(64, 24);
        if (restarted || !now.valid()) {
            bus.say("A14 USB speed: %s: the drive stopped, back to the first settings\n", step.name);
            return;
        }
        const bool keep = uint64_t(now.average) * 20 <= uint64_t(best.average) * 19;
        if (keep) best = now;
        else bus.core(step.reg, before);
        report(step.name, now, keep ? ", kept" : ", put back");
    }

    // What Linux runs with, so it stays whatever it brings.
    A14_USB_SMALL bool settle(const char *name, Speed &best) {
        const Speed now = measure(64, 24);
        if (!now.valid() || restarted) return false;
        report(name, now, "");
        best = now;
        return true;
    }

public:
    explicit constexpr Tuner(Bus &b) : bus(b) {}

    // Before every restart of the controller, now and later.
    A14_USB_SMALL void restarting() {
        if (!first[0] && !first[1]) return;
        for (unsigned i = 0; i < kChangedCount; ++i) bus.core(kChanged[i], first[i]);
        restarted = true;
    }

    A14_USB_SMALL void run() {
        for (unsigned i = 0; i < kChangedCount; ++i) first[i] = bus.core(kChanged[i]);
        bus.say("A14 USB core: id=%08x bursts=%08x %08x thresholds=%08x %08x control=%08x user=%08x %08x %08x pipe=%08x fifos=%08x %08x\n",
                bus.core(kIdentity), first[0], first[1], bus.core(kTxThreshold), first[2], bus.core(kControl), bus.core(kUser), first[3], bus.core(kUser2),
                first[4], bus.core(kTxFifo), bus.core(kRxFifo));
        for (uint32_t kilobytes = 4; kilobytes <= 64; kilobytes *= 2) {
            const Speed s = measure(kilobytes, 8);
            bus.say("A14 USB speed: at first: %u KB in %u us (%u to %u)\n", kilobytes, s.average, s.least, s.most);
        }
        Speed best = measure(64, 24);
        if (!best.valid() || restarted) return;
        report("at first", best, "");
        const Speed start = best;
        if (bus.vote() && !settle("faster bus", best)) return;
        if (bus.clock() && !settle("faster clock", best)) return;
        static constexpr Step steps[] = {
            {"longer bursts", kBurst0, 0, 0x0e, 0},             // 4, 8 and 16 beats
            {"more requests at once", kBurst1, 0, 0xf00, 0},
            {"no receive limit", kRxThreshold, 1u << 29 | 1u << 26, 0, 0},
            {"any burst length", kBurst0, 0, 0x01, 0},
            {"other park mode", kUser1, 0, 0, 1u << 17},
            {"no idle link", kPipe, 1u << 17, 0, 0},
        };
        for (const Step &step : steps) attempt(step, best);
        if (!restarted) bus.say("A14 USB speed: %u MB/s at first, %u MB/s now\n", 65536 / start.average, 65536 / best.average);
    }
};

}
