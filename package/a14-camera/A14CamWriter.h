// SPDX-License-Identifier: GPL-2.0-only
// The part of the image front end (IFE 0) that writes a raw stream into memory, after Linux camss-vfe-680.c: write master 24 takes what
// the decoder's RDI 0 delivers. Nothing of the image processor itself is used. Io supplies read(reg) and write(reg, value).
// The address is 32 bits wide and is taken at the decoder's next update (A14CamCsid.h).
#pragma once
#include <stdint.h>

namespace a14 {

template <class Io> struct CamWriter {
    static constexpr uint32_t kClient = 0xe00 + 0x100 * 24;
    enum : uint32_t {
        Cfg = kClient, Address = kClient + 0x4, FrameBytes = kClient + 0x8, Image0 = kClient + 0xc, Image1 = kClient + 0x10, Image2 = kClient + 0x14,
        Packer = kClient + 0x18, IrqPeriod = kClient + 0x30, IrqPattern = kClient + 0x34, DropPeriod = kClient + 0x38, DropPattern = kClient + 0x3c,
        Prefetch = kClient + 0x60, PrefetchMost = kClient + 0x64, LastAddress = kClient + 0x70,
        TopMask = 0x34, BusMask = 0xc18, Violation = 0xc64, Overflow = 0xc68, ImageViolation = 0xc70,
    };
    Io &io;

    // stride: bytes from one line to the next, a multiple of 16.
    void start(uint32_t stride, uint32_t height) {
        io.write(Image0, height << 16 | stride >> 4);
        io.write(Image1, 0);
        io.write(Image2, stride);
        io.write(Packer, 0);
        io.write(FrameBytes, stride * height);
        io.write(Prefetch, 1);
        io.write(PrefetchMost, ~0u);
        io.write(DropPattern, 1);       // every picture
        io.write(DropPeriod, 0);
        io.write(IrqPattern, 1);
        io.write(IrqPeriod, 0);
        io.write(TopMask, 0);           // no interrupts of its own
        io.write(TopMask + 4, 0);
        io.write(BusMask, 0);
        io.write(BusMask + 4, 0);
        io.write(Cfg, 1);
    }
    void target(uint32_t address) { io.write(Address, address); }
    void stop() { io.write(Cfg, 0); }
    // The address of the buffer that it took last; all ones without an answer.
    uint32_t last() { return io.read(LastAddress); }
};

}  // namespace a14
