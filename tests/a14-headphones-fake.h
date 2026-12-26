// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14Headphones.h"
#include "a14-speakers-fake.h"
#include <cstring>
#include <utility>
#include <vector>

// The headphone chip on its two buses, on top of the speakers' registers. As on theirs, it needs clocks, pins and a fresh number.
struct Chip : Fake {
    struct Bus {
        uint32_t block, part, clock, resets, resetAt, pins, side, place;
        bool given = false, numbered = false, seen = false;
        uint32_t set = 0;
        std::deque<uint32_t> answers;
        uint32_t ports[0x1000] = {};  // the chip's registers for its ports
    } buses[2] = {{a14::kSendWire, a14::kSend, 0, a14::kSendResets, 0x10, 0, 3, 1, {}, {}, {}, {}, {}, {}}, {a14::kReceiveWire, a14::kReceive, 0x100, a14::kResets, 0xa0, 3, 4, 2, {}, {}, {}, {}, {}, {}}};
    uint64_t seenUs = 0;
    uint32_t chip[0x4000] = {}, toNobody = 0, earlyWire = 0, writes = 0;
    bool there = true, inJack = false, headset = false, deafChip = false;
    std::vector<std::pair<uint32_t, uint32_t>> log;  // what was written into the chip

    Chip() { chipReset(); }
    void chipReset() {
        std::memset(chip, 0, sizeof chip);
        chip[0x3014] = 0x39; chip[0x3103] = 0x16; chip[0x3403] = 0x0d; chip[0x3404] = 0x01; chip[0x346b] = 0xff; chip[0x3009] = 0x0c;
        chip[0x30d3] = chip[0x30d6] = 0x80; chip[0x30d1] = 0x46; chip[0x3409] = 0xf0; chip[0x31b1] = 0;
    }
    bool powered(const Bus &b) {
        const bool voice = b.block != a14::kSendWire || (Fake::reg(a14::kVoice, 8) & 3) == 1;
        return voice && Fake::reg(a14::kVoice, 0) & 1 && reg(b.part, b.clock) & 1 && reg(b.part, b.clock + 4) & 1 && (reg(b.part, b.clock + 8) & 3) == 1;
    }
    bool wired(const Bus &b) {
        const auto good = [&](uint32_t n, uint32_t pull) { return (reg(a14::kPins, 0x1000 * n) & 0x3ff) == (1 << 2 | pull); };
        return good(b.pins, 0) && good(b.pins + 1, 2) && good(b.pins + 2, 2);
    }
    bool busRuns(const Bus &b) { return powered(b) && wired(b) && reg(b.block, 0x5060) == 1 && reg(b.block, 4) == 3 && !(reg(b.resets, b.resetAt) & 2); }
    bool chipAwake() { return there && (reg(a14::kChipPin, 0) & 0x23c) == 0x200 && reg(a14::kChipPin, 4) == 2; }
    // Samples get into the chip, both sides of the bus agree on where, and the supplies are on.
    bool flows() {
        const Bus &b = buses[1];
        const auto both = [&](uint32_t port, uint32_t channels) {
            const uint32_t here = reg(b.block, 0x1164 + 0x100 * (port - 1)), there = 0x100 * port;
            return b.ports[there + 0x30] == channels && here == (b.ports[there + 0x32] | b.ports[there + 0x34] << 8 | channels << 24) &&
                   reg(b.block, 0x1168 + 0x100 * (port - 1)) == b.ports[there + 0x38] && reg(b.block, 0x112c + 0x100 * (port - 1)) == b.ports[there + 3];
        };
        return reg(b.part, 0x180) == 5 && reg(b.part, 0x188) == 6 &&  // else the part asks for no samples (a14-usb-36)
               b.set == 1 && b.ports[0xf0] == 1 && both(1, 3) && both(2, 1) && (chip[0x3008] & 0xcd) == 0xcd && (chip[0x3009] & 0x30) == 0x30 &&
               (reg(b.part, 0x400) & 0x20) && (reg(b.part, 0x4c0) & 0x20);
    }
    // A headset's microphone gets through to both paths.
    bool micHeard() {
        const Bus &b = buses[0];
        const auto r = [&](uint32_t at) { return reg(b.part, at); };
        return headset && inJack && b.set == 1 && b.ports[0xf0] == 1 && b.ports[0x130] == 2 && reg(b.block, 0x1264) == (1 | 1 << 8 | 2 << 24) &&
               b.ports[0x132] == 1 && b.ports[0x134] == 1 && !b.ports[0x138] && !reg(b.block, 0x1268) && (chip[0x3023] & 0xc0) == 0x40 &&
               (chip[0x3408] & 0x18) == 0x18 && (chip[0x3409] & 0x20) && (chip[0x3410] & 0xf0) == 0x30 && (chip[0x300f] & 0x3f) == 10 &&
               (r(0x100) & 15) == 2 && (r(0x108) & 15) == 2 && (r(0x104) & 3) == 1 && (r(0x10c) & 3) == 1 && (r(0x400) & 0x3f) == 0x24 &&
               (r(0x480) & 0x3f) == 0x24 && r(0x40c) == 26 && r(0x48c) == 26;
    }
    // What the ears get.
    bool heard() { return flows() && (chip[0x3009] & 0xc0) == 0xc0 && !(reg(a14::kReceive, 0x400) & 0x10) && !(reg(a14::kReceive, 0x4c0) & 0x10); }
    void look() {
        // The voltmeter: 1.3 V with a headset, next to nothing with headphones, all of the supply with nothing there.
        const bool measures = (chip[0x3015] & 0x80) && (chip[0x3120] & 0x18) == 8 && (chip[0x3121] & 0x70) == 0x10;
        chip[0x3125] = measures ? 0x40 : 0;
        chip[0x3126] = !measures || (chip[0x3023] & 0xc0) != 0x40 ? 0 : !inJack ? 144 : headset ? 104 : 1;
        if (!chipAwake()) { buses[0].numbered = buses[1].numbered = false; chipReset(); return; }
        for (Bus &b : buses) if (busRuns(b) && !b.given) b.given = b.numbered = b.seen = true;
        // The switch: it tells when the chip has seen what it waits for during 96 ms.
        if (!(chip[0x3014] & 0x80) || bool(chip[0x3014] & 0x20) != inJack) seenUs = us;
        else if (us - seenUs >= 96000) chip[0x346e] |= 0x10;
    }
    Bus *bus(uint32_t block) { for (Bus &b : buses) if (b.block == block) return &b; return nullptr; }

    uint32_t read(uint32_t block, uint32_t r) {
        Bus *b = bus(block);
        if (!b) return Fake::read(block, r);
        if (!powered(*b)) ++earlyWire;
        look();
        switch (r) {
        case 0x0000: return 0x02000000;
        case 0x0100: return 8 << 15 | 8 << 10 | 4 << 5 | 9;
        case 0x5064: return busRuns(*b);
        case 0x1090: return b->seen && busRuns(*b) ? 1u << 2 * b->place : 0;
        case 0x104c: return b->set;
        case 0x5050: return uint32_t(b->answers.size()) << 16;
        case 0x5040: { const uint32_t a = b->answers.empty() ? 0 : b->answers.front(); if (!b->answers.empty()) b->answers.pop_front(); return a; }
        }
        if (r == 0x530 + 8 * b->place) return 0x01170220 | b->side << 0 | 0;
        if (r == 0x534 + 8 * b->place) return 0x000d;
        return reg(block, r);
    }
    void write(uint32_t block, uint32_t r, uint32_t v) {
        Bus *b = bus(block);
        if (!b) { Fake::write(block, r, v); look(); return; }
        if (!powered(*b)) ++earlyWire;
        reg(block, r) = v;
        if (r == 0x08 && v & 1) { b->given = b->seen = false; b->set = 0; reg(block, 4) = reg(block, 0x5060) = 0; }
        look();
        if (r != 0x5020 && r != 0x5024) return;
        const uint32_t to = v >> 20 & 15, at = v & 0xffff, what = v >> 24;
        if (!b->numbered || !busRuns(*b) || deafChip || (to != b->place && to != 15)) { ++toNobody; return; }
        if (r == 0x5024) { b->answers.push_back((v >> 16 & 15) << 8 | (at < 0x4000 ? chip[at] : 0)); return; }
        if (to == 15) { if ((at == 0x60 || at == 0x70) && what == 0xf) b->set = at == 0x70; return; }
        if (at < 0x1000) {
            b->ports[at] = what;
            return;
        }
        ++writes;
        // The amplifiers may only come on once samples flow, and the sound itself later still.
        if (at == 0x3009 && what & 0xc0 && !(chip[at] & 0xc0) && !(flows() && reg(a14::kReceive, 0x400) & 0x10)) ++loudEarly;
        log.emplace_back(at, what);
        if (at == 0x3471) chip[0x346e] &= ~what;
        else if (at < 0x4000) chip[at] = what;
        look();
    }
};
