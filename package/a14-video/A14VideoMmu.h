// SPDX-License-Identifier: GPL-2.0-only
// A translation of the SMMU (0x15000000) for the video decoder: which of this machine's memory the decoder and its own processor reach,
// and under which addresses. Under Windows Qualcomm's hypervisor sets this up; this kernel runs without it. After Linux arm-smmu.c
// (arm_smmu_write_context_bank, arm_smmu_write_s2cr/smr) and io-pgtable-arm.c: one context bank, stage 1, AArch64 tables with 4 KiB
// pages for addresses below 4 GiB (three levels, the first with four entries).
// Io: read(reg), write(reg, value) on the SMMU's registers. Pages: page(n) gives the n-th of `count` zeroed table pages as
// {uint64_t *words, uint64_t physical}; the SMMU reads them from memory, so the caller sees to it that they are there (no cache).
#pragma once
#include <stdint.h>

namespace a14 {

enum VideoMmuAnswer : int { kMmuDone, kMmuOdd, kMmuNoBank, kMmuNoPlace, kMmuNoPages, kMmuRefused, kMmuTaken };

template <class Io, class Pages> struct VideoMmu {
    static constexpr uint32_t kMostStreams = 6;
    static constexpr uint64_t kEntry = 0x3 | 1u << 10 | 3u << 8 | 1u << 11 | 1u << 6 | 1u << 2;    // page, accessed, shared, not global,
                                                                                                    // unprivileged, cached memory
    Io &io;
    Pages &pages;
    uint32_t bank = ~0u, base = 0, groups = 0, used = 0, streams = 0;
    uint32_t back[7] = {};                          // after enable(): tables low and high, attributes, TCR, TCR2, table kind, ACTLR
    uint32_t found = 0, busy = 0, kept = 0;         // for the log: the picked bank's control word as found, banks that are on, and after enable()
    uint32_t place[kMostStreams] = {};
    bool on = false;

    VideoMmu(Io &i, Pages &p) : io(i), pages(p) {}

    // Finds a context bank that nothing uses: no stream goes to it and it is switched off (bit 0 of its control word; in a14-usb-61
    // no bank of the laptop read 0 there, so the other bits of a bank that is off are whatever the firmware left). The last bank is the port's own "straight
    // through" (A14Smmu.h), so the search starts below it, or below `below` after a bank that did not take enable().
    VideoMmuAnswer pick(uint32_t below = ~0u) {
        const uint32_t id0 = io.read(0x20), id1 = io.read(0x24), id2 = io.read(0x28);
        busy = 0;
        const uint32_t first = 1u << ((id1 >> 28 & 7) + 1), banks = id1 & 0xff;
        // 4 KiB register pages, stage 1, no extended stream numbers, 4 KiB tables.
        if (id0 == ~0u || id1 >> 31 || !(id0 >> 30 & 1) || (id0 >> 8 & 1) || !(id2 >> 12 & 1) || banks < 3 || (first + banks) << 12 > 0x100000)
            return kMmuOdd;
        groups = (id0 & 0xff) < 128 ? id0 & 0xff : 128;
        for (uint32_t b = 0; b < banks; ++b) {
            const uint32_t state = io.read((first + b) << 12);
            if (state != ~0u && (state & 1)) ++busy;
        }
        for (uint32_t b = below < banks - 1 ? below : banks - 1; b-- > 0;) {
            bool free = true;
            for (uint32_t i = 0; i < groups && free; ++i)
                if (io.read(0x800 + 4 * i) >> 31 && (io.read(0xc00 + 4 * i) & 0x300ff) == b) free = false;
            const uint32_t at = (first + b) << 12;
            const uint32_t state = io.read(at);
            if (!free || state == ~0u || (state & 1)) continue;
            found = state;
            bank = b;
            base = at;
            oas = id2 >> 4 & 7;
            return kMmuDone;
        }
        return kMmuNoBank;
    }
    // `bytes` of memory at `physical` appear to the decoder at `address`. All three are multiples of 4096. Before enable().
    VideoMmuAnswer map(uint32_t address, uint64_t physical, uint32_t bytes) {
        if ((address | physical | bytes) & 4095 || bytes > ~address + 1ull) return kMmuOdd;
        if (!used) {
            if (!pages.count) return kMmuNoPages;
            used = 1;
        }
        for (uint32_t done = 0; done < bytes; done += 4096) {
            const uint32_t a = address + done;
            uint64_t *table = pages.page(0).words;
            const uint32_t index[2] = {a >> 30, a >> 21 & 511};
            for (uint32_t level = 0; level < 2; ++level) {
                uint64_t &entry = table[index[level]];
                if (!(entry & 1)) {
                    if (used == pages.count) return kMmuNoPages;
                    entry = pages.page(used).physical | 3;
                    table = pages.page(used++).words;
                } else {
                    uint32_t n = 1;
                    while (n < used && pages.page(n).physical != (entry & 0xfffffffff000ull)) ++n;
                    if (n == used) return kMmuOdd;
                    table = pages.page(n).words;
                }
            }
            if (table[a >> 12 & 511] & 1) return kMmuTaken;
            table[a >> 12 & 511] = (physical + done) | kEntry;
        }
        return kMmuDone;
    }
    // Switches the translation on. Nothing goes through it before route().
    VideoMmuAnswer enable() {
        if (bank == ~0u || !used) return kMmuOdd;
        const uint64_t root = pages.page(0).physical | uint64_t(bank) << 48;        // the bank's number is its ASID, as in Linux
        io.write(base + 0x58, io.read(base + 0x58));                                // forget old faults
        io.write(base + 0x4, 0);                                                    // ACTLR: a bank that nobody used holds chance values
        io.write(0x1800 + 4 * bank, 1);                                             // 64-bit tables
        io.write(0x1000 + 4 * bank, 1u << 16 | 0xfu << 12 | 3u << 8);               // stage 1; write-back, not shared when let through
        io.write(base + 0x10, oas | 1u << 4 | 7u << 15);                            // TCR2: address size, 16-bit ASID, sign bit
        io.write(base + 0x30, 32 | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23);       // TCR: 4 GiB, cached walks, no second table
        io.write(base + 0x20, uint32_t(root));
        io.write(base + 0x24, uint32_t(root >> 32));
        io.write(base + 0x28, 0);
        io.write(base + 0x2c, 0);
        io.write(base + 0x38, 0xf404ff44);                                          // memory kinds: 1 is cached memory
        io.write(base + 0x3c, 0);
        flush();
        io.write(base, 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12);           // on; faults go back to the device, not to an interrupt
        kept = io.read(base);
        back[0] = io.read(base + 0x20);
        back[1] = io.read(base + 0x24);
        back[2] = io.read(0x1000 + 4 * bank);
        back[3] = io.read(base + 0x30);
        back[4] = io.read(base + 0x10);
        back[5] = io.read(0x1800 + 4 * bank);
        back[6] = io.read(base + 0x4);
        // On, faults reported, the tables' place kept, and a stage 1 bank. In a14-usb-70v the laptop's SMMU did not keep bit 12 of
        // the control word (it gave 0x27 for 0x1027), and the bits of its attribute word below the kind are not known to be kept.
        on = (kept & 0x27) == 0x27 && back[0] == uint32_t(root) && back[1] == uint32_t(root >> 32) && (back[2] >> 16 & 3) == 1;
        if (!on) io.write(base, found);
        return on ? kMmuDone : kMmuRefused;
    }
    // Forgets what the SMMU remembers of the tables.
    void flush() {
        io.write(base + 0x610, bank);
        io.write(base + 0x7f0, 0);
        for (unsigned i = 0; i < 1000 && (io.read(base + 0x7f4) & 1); ++i) {}
    }
    // The decoder's accesses under this stream number go through the translation. The target is written before what it matches.
    VideoMmuAnswer route(uint32_t stream) {
        if (!on) return kMmuOdd;
        uint32_t room = groups;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t match = io.read(0x800 + 4 * i);
            if (!(match >> 31)) {
                if (room == groups) room = i;
                continue;
            }
            // Somebody has this stream already.
            if (!((match ^ stream) & 0x7fff & ~(match >> 16))) return kMmuTaken;
        }
        if (room == groups || streams == kMostStreams) return kMmuNoPlace;
        io.write(0xc00 + 4 * room, bank);
        if ((io.read(0xc00 + 4 * room) & 0x300ff) != bank) return kMmuRefused;
        io.write(0x800 + 4 * room, 1u << 31 | stream);
        if (io.read(0x800 + 4 * room) != (1u << 31 | stream)) {
            io.write(0x800 + 4 * room, 0);
            return kMmuRefused;
        }
        place[streams++] = room;
        return kMmuDone;
    }
    // What the translation refused since the last look: {status, kind, address}; all 0 for nothing. The look forgets it.
    struct Refusal { uint32_t status, kind; uint64_t address; };
    Refusal refused() {
        // Bit 10 is set in every bank of this laptop, also in those that the firmware uses, and stays when written: no fault.
        const uint32_t status = io.read(base + 0x58);
        if (!(status & ~0x400u) || status == ~0u) return {0, 0, 0};
        const Refusal r = {status, io.read(base + 0x68), io.read(base + 0x60) | uint64_t(io.read(base + 0x64)) << 32};
        io.write(base + 0x58, status);
        return r;
    }
    // Takes the streams away again and switches the translation off. The decoder must be stopped.
    void off() {
        while (streams) io.write(0x800 + 4 * place[--streams], 0);
        if (bank == ~0u) return;
        io.write(base, found & ~1u);                                                // as it was found
        flush();
        io.write(base + 0x20, 0);
        io.write(base + 0x24, 0);
        on = false;
    }

private:
    uint32_t oas = 0;
};

}  // namespace a14
