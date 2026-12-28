// SPDX-License-Identifier: GPL-2.0-only
// The decoder behind the lane receiver (CSID 0), after Linux camss-csid-680.c: its reset, one raw stream (RDI 0) from the lanes to the
// writer of A14CamWriter.h, and what it has seen. Linux waits for the decoder's interrupt; this asks its status registers instead.
// Io supplies read(reg), write(reg, value) and sleep(ms). Wrapper is the block in front of all decoders (one register is used).
#pragma once
#include <stdint.h>

namespace a14 {

template <class Io, class Wrapper> struct CamCsid {
    enum : uint32_t {
        ResetCfg = 0xc, ResetCmd = 0x10, IrqCmd = 0x14, RegUpdate = 0x18,
        TopStatus = 0x7c, TopMask = 0x80, TopClear = 0x84, DoneStatus = 0x8c, DoneMask = 0x90, DoneClear = 0x94,
        RxStatus = 0x9c, RxClear = 0xa4, RdiStatus = 0xec, RdiMask = 0xf0, RdiClear = 0xf4,
        RxCfg0 = 0x200, RxCfg1 = 0x204, Packets = 0x240, CrcErrors = 0x248,
        RdiCfg0 = 0x500, RdiCtrl = 0x504, RdiCfg1 = 0x510, DropPeriod = 0x544, IrqPattern = 0x548, IrqPeriod = 0x54c,
        ResetDone = 1u << 0, UpdateDone = 1u << 23, FrameStart = 1u << 12, PictureDone = 1u << 14, Enable = 1u << 31,
        UpdateRdi0 = 1u << 4 | 1u << 20,
    };
    static constexpr unsigned kResetMs = 500;
    Io &io;
    Wrapper &wrapper;
    uint32_t topSeen = 0, rxSeen = 0, rdiSeen = 0;      // every event since the reset, for the log
    unsigned pictures = 0, updates = 0;
    bool taken = false;     // the writer has taken the address that it was given last
    uint32_t lastRdi = 0;       // the stream's events that the last poll() found

    // Answers whether the decoder said that it is done. The masks are set either way, as Linux does after its reset.
    bool reset() {
        topSeen = rxSeen = rdiSeen = 0;
        pictures = updates = 0;
        io.write(IrqCmd, 1);
        io.write(ResetCfg, 1u << 0 | 1u << 4);      // at once, and the registers keep their values
        io.write(ResetCmd, 1u << 0 | 1u << 1);
        bool done = false;
        for (unsigned ms = 0; ms <= kResetMs && !done; ++ms) {
            const uint32_t top = io.read(TopStatus);
            if (top != ~0u && (top & ResetDone)) {
                io.write(TopClear, top);
                io.write(IrqCmd, 1);
                done = true;
            } else io.sleep(1);
        }
        for (unsigned i = 0; i < 4; ++i) io.write(RdiMask + 0x10 * i, UpdateDone);
        io.write(DoneClear, ~0u);
        io.write(DoneMask, ~0u);
        io.write(TopMask, ~0u);
        return done;
    }
    // lanes data lanes in the places of `places` (4 bits each), from receiver number `phy`, CSI-2 data type `type`.
    void stream(bool on, unsigned lanes, uint32_t places, unsigned phy, uint8_t type) {
        wrapper.write(0, 1u << 8 | 1u << 0);        // decoder 0: its own input, output to the writer
        io.write(DropPeriod, 0);
        // The payload as it comes, virtual channel 0, and 0 as this stream's name inside the decoder.
        const uint32_t cfg0 = 0xfu << 12 | uint32_t(type) << 16;
        io.write(RdiCfg0, cfg0);
        io.write(RdiCfg1, 1u << 0 | 1u << 2 | 1u << 4 | 1u << 5 | 1u << 6 | 1u << 7 | 1u << 8 | 1u << 15);
        io.write(IrqPeriod, 0);
        io.write(IrqPattern, 1);
        io.write(RdiCtrl, 0);
        io.write(RdiCfg0, on ? cfg0 | Enable : cfg0);
        io.write(RxCfg0, (lanes - 1) | places << 4 | uint32_t(phy + 1) << 20);
        io.write(RxCfg1, 1);                        // correct single-bit errors in packet headers
        io.write(RdiCtrl, on ? 1 : 0);              // go on, or halt, at the next picture's edge
    }
    // Makes the writer take the address that it was given last.
    void update() {
        taken = false;
        io.write(RegUpdate, UpdateRdi0);
    }
    // What Linux's interrupt routine does. Answers whether a picture was finished since the last call.
    bool poll() {
        const uint32_t top = io.read(TopStatus);
        if (top == ~0u) return false;
        io.write(TopClear, top);
        const uint32_t rx = io.read(RxStatus);
        io.write(RxClear, rx);
        const uint32_t done = io.read(DoneStatus);
        io.write(DoneClear, done);
        const uint32_t rdi = io.read(RdiStatus);
        if (rdi) io.write(RdiClear, rdi);
        io.write(IrqCmd, 1);
        topSeen |= top;
        rxSeen |= rx;
        rdiSeen |= rdi;
        lastRdi = rdi;
        if (rdi & UpdateDone) {
            ++updates;
            taken = true;
            io.write(RegUpdate, 0);
        }
        if (!(done & PictureDone)) return false;
        ++pictures;
        return true;
    }
    uint32_t packets() { return io.read(Packets); }
    uint32_t crcErrors() { return io.read(CrcErrors); }
};

}  // namespace a14
