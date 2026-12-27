// SPDX-License-Identifier: GPL-2.0-only
// The camera control bus (CCI): Qualcomm's I2C controller for image sensors, after Linux i2c-qcom-cci.c ("qcom,msm8996-cci"). It works
// through queues of commands; this asks for the result instead of waiting for an interrupt, which a few register reads at the start do not
// need. Io supplies read(reg), write(reg, value) and sleep(ms).
// The timings are Linux's for 100 kHz at a 37.5 MHz clock. With the crystal's 19.2 MHz the bus runs at about half of that.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Io> struct Cci {
    enum : uint32_t {
        HwVersion = 0x0, ResetCmd = 0x4, QueueStart = 0x8, HaltReq = 0x34,
        IrqGlobalClear = 0xc00, IrqMask = 0xc04, IrqClear = 0xc08, IrqStatus = 0xc0c,
        ResetAll = 0x0f73f3f7, ResetDone = 1u << 24,
        SetParam = 1, Report = 8, Write = 9, Read = 10, ReportIrq = 1u << 8,
    };
    enum : int { Ok = 0, NoAnswer = -6, Failed = -5, TimedOut = -60, Invalid = -22 };     // the device did not acknowledge; the bus; no result
    static constexpr unsigned kMostWrite = 11, kMostRead = 12, kTimeoutMs = 100;
    static constexpr uint32_t kQueueSize[2] = {64, 16};
    Io &io;
    uint32_t lastStatus = 0;        // for the log: the events of the last command

    static constexpr uint32_t ctl(unsigned m, unsigned n) { return 0x100 + 0x100 * m + 4 * n; }     // SCL, SDA 0 to 2, MISC
    static constexpr uint32_t readData(unsigned m) { return 0x118 + 0x100 * m; }
    static constexpr uint32_t readLevel(unsigned m) { return 0x11c + 0x100 * m; }
    static constexpr uint32_t queue(unsigned m, unsigned q, unsigned n) { return 0x300 + 0x200 * m + 0x100 * q + 4 * n; }  // exec, current, command, report, load
    static constexpr uint32_t done(unsigned m, unsigned q) { return q ? 1u << (12 * m) : 1u << (4 + 12 * m); }  // read done; queue 0's report
    static constexpr uint32_t report(unsigned m, unsigned q) { return 1u << (4 + 12 * m + 4 * q); }
    static constexpr uint32_t errors(unsigned m) { return m ? 0x60ee6000u : 0x18000ee6u; }
    static constexpr uint32_t nack(unsigned m) { return m ? 3u << 29 : 3u << 27; }
    static constexpr uint32_t haltAck(unsigned m) { return 1u << (25 + m); }
    static constexpr uint32_t resetOf(unsigned m) { return m ? 0x0003f001u : 0x000003f1u; }

    // Takes the events that are there and clears them.
    uint32_t events() {
        const uint32_t v = io.read(IrqStatus);
        if (v == ~0u) return 0;
        if (v) {
            io.write(IrqClear, v);
            io.write(IrqGlobalClear, 1);
        }
        return v;
    }
    bool waitFor(uint32_t mask, uint32_t &seen) {
        seen = 0;
        for (unsigned ms = 0; ms <= kTimeoutMs; ++ms) {
            seen |= events();
            if (seen & mask) return true;
            io.sleep(1);
        }
        return false;
    }
    void timings(unsigned m) {
        io.write(ctl(m, 0), 201u << 16 | 174);      // SCL high, low
        io.write(ctl(m, 1), 204u << 16 | 231);      // set-up of stop, of a repeated start
        io.write(ctl(m, 2), 22u << 16 | 162);       // hold of data, of start
        io.write(ctl(m, 3), 227);                   // free time between stop and start
        io.write(ctl(m, 4), 6u << 4 | 3);           // read hold, spike filter; no clock stretching
    }
    bool start(unsigned m) {
        if (m > 1 || io.read(HwVersion) == ~0u) return false;
        (void)events();
        io.write(IrqMask, 0x01111111u | 3u << 25 | errors(0) | errors(1));
        io.write(ResetCmd, ResetAll);
        uint32_t seen = 0;
        if (!waitFor(ResetDone, seen)) return false;
        timings(m);
        return true;
    }
    // After an error the controller's half for this bus is stopped and started again, as Linux's interrupt routine does.
    void recover(unsigned m) {
        uint32_t seen = 0;
        io.write(HaltReq, 1u << m);
        if (waitFor(haltAck(m), seen)) {
            io.write(ResetCmd, resetOf(m));
            (void)waitFor(ResetDone, seen);
        } else {
            io.write(ResetCmd, ResetAll);
            (void)waitFor(ResetDone, seen);
        }
        timings(m);
    }
    int run(unsigned m, unsigned q, uint32_t wanted) {
        io.write(queue(m, q, 0), io.read(queue(m, q, 1)));
        io.write(QueueStart, 1u << (2 * m + q));
        uint32_t seen = 0;
        const bool ended = waitFor(wanted | errors(m), seen);
        lastStatus = seen;
        if (ended && !(seen & errors(m))) return Ok;
        recover(m);
        return !ended ? TimedOut : seen & nack(m) ? NoAnswer : Failed;
    }
    // A queue has to be empty before a command goes in.
    int emptied(unsigned m, unsigned q) {
        const uint32_t words = io.read(queue(m, q, 1));
        if (words == ~0u || words >= kQueueSize[q]) return Invalid;
        if (!words) return Ok;
        io.write(queue(m, q, 4), Report | ReportIrq);
        return run(m, q, report(m, q));
    }
    int write(unsigned m, uint8_t address, const uint8_t *bytes, unsigned count) {
        if (m > 1 || !count || count > kMostWrite) return Invalid;
        if (const int error = emptied(m, 0)) return error;
        io.write(queue(m, 0, 4), SetParam | uint32_t(address & 0x7f) << 4);
        uint8_t load[12] = {uint8_t(Write | count << 4)};
        for (unsigned i = 0; i < count; ++i) load[1 + i] = bytes[i];
        for (unsigned i = 0; i < 1 + count; i += 4)
            io.write(queue(m, 0, 4), load[i] | load[i + 1] << 8 | load[i + 2] << 16 | uint32_t(load[i + 3]) << 24);
        io.write(queue(m, 0, 4), Report | ReportIrq);
        return run(m, 0, report(m, 0));
    }
    int read(unsigned m, uint8_t address, uint8_t *bytes, unsigned count) {
        if (m > 1 || !count || count > kMostRead) return Invalid;
        if (const int error = emptied(m, 1)) return error;
        io.write(queue(m, 1, 4), SetParam | uint32_t(address & 0x7f) << 4);
        io.write(queue(m, 1, 4), Read | count << 4);
        if (const int error = run(m, 1, done(m, 1))) return error;
        uint32_t words = io.read(readLevel(m));
        if (words != count / 4 + 1) return Failed;
        // The first byte of the first word is not the device's.
        for (unsigned at = 0, skip = 1; words; --words) {
            const uint32_t v = io.read(readData(m));
            for (unsigned i = skip; i < 4 && at < count; ++i) bytes[at++] = uint8_t(v >> (8 * i));
            skip = 0;
        }
        return Ok;
    }
    // A register of a sensor with 16-bit register numbers.
    int readRegister(unsigned m, uint8_t address, uint16_t reg, uint8_t *bytes, unsigned count) {
        const uint8_t number[2] = {uint8_t(reg >> 8), uint8_t(reg)};
        const int error = write(m, address, number, 2);
        return error ? error : read(m, address, bytes, count);
    }
};

}  // namespace a14
