// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A14Speakers.h"
#include <cstdint>
#include <deque>
#include <map>

// The registers, with the behaviour that qcom.c counts on: the bus runs once its clocks and it are on, finds both amplifiers when their
// reset pin goes high, and answers read commands.
struct Fake {
    std::map<uint64_t, uint32_t> regs;
    std::deque<uint32_t> answers;
    uint64_t us = 0;
    uint32_t early = 0, outside = 0, stale = 0;
    bool busWorks = true;
    uint32_t amps[3][0x4000] = {}, set = 0, loudEarly = 0, orders = 0;
    uint32_t left = 1;  // where the left one ended up
    bool switches = true;
    // An amplifier that comes out of reset has no number. The controller gives out numbers only once after it was reset, and goes on
    // showing the old ones (a14-usb-33: the second run got no answers).
    bool numbered = false, given = false, seen = false;
    uint32_t openings = 0, ignored = 0;

    uint32_t &reg(uint32_t block, uint32_t r) { return regs[uint64_t(block) << 32 | r]; }
    bool clocks() { return (reg(a14::kVoice, 0) & 1) && (reg(a14::kSpeaker, 0) & 1) && (reg(a14::kSpeaker, 8) & 3) == 1; }
    bool runs() { return busWorks && clocks() && reg(a14::kWire, 0x5060) == 1 && reg(a14::kWire, 4) == 3 && !(reg(a14::kResets, 0xb0) & 2); }
    bool awake() { return (reg(a14::kPins, 0xc000) & 0x23c) == 0x200 && reg(a14::kPins, 0xc004) == 2; }

    void enumerate() {
        if (!awake()) numbered = false;
        else if (runs() && !given) numbered = given = seen = true;
    }
    bool listens() { return runs() && awake() && numbered; }
    uint32_t read(uint32_t block, uint32_t r) {
        if (r % 4 || r + 4 > a14::kSoundBlockBytes[block] || (block == a14::kSlew && r != 0xa000)) ++outside;  // the rest of it does not answer
        if (block == a14::kWire && !clocks()) ++early;
        if (block == a14::kWire) switch (r) {
        case 0x0000: return 0x02000000;
        case 0x0100: return 8 << 15 | 8 << 10 | 4 << 5 | 9;
        case 0x5064: return runs();
        case 0x1090: return runs() && seen ? 0x14 : 0;
        case 0x104c: return set;
        case 0x538: case 0x540: return (r == 0x538) == (left == 1) ? 0x02170220 : 0x02170221;
        case 0x53c: case 0x544: return 0x0004;
        case 0x5050: return uint32_t(answers.size()) << 16;
        case 0x5040: { const uint32_t a = answers.empty() ? 0 : answers.front(); if (!answers.empty()) answers.pop_front(); return a; }
        }
        return reg(block, r);
    }
    void write(uint32_t block, uint32_t r, uint32_t v) {
        if (r % 4 || r + 4 > a14::kSoundBlockBytes[block] || (block == a14::kSlew && r != 0xa000)) ++outside;  // the rest of it does not answer
        if (block == a14::kWire && !clocks()) ++early;
        reg(block, r) = v;
        if (block == a14::kWire && r == 0x08 && v & 1) {
            given = seen = false;
            set = 0;
            reg(a14::kWire, 4) = reg(a14::kWire, 0x5060) = 0;
        }
        openings += block == a14::kWire && r == 0x5060;
        enumerate();
        if (block == a14::kWire && (r == 0x5020 || r == 0x5024) && !listens()) ++ignored;
        if (block == a14::kWire && r == 0x308) answers.clear();
        if (block == a14::kWire && r == 0x5020 && listens()) {
            const uint32_t to = v >> 20 & 15, at = v & 0xffff, what = v >> 24;
            ++orders;
            if (to == 15 && (at == 0x60 || at == 0x70) && what == 0xf && (v >> 16 & 15) == 15 && switches) set = at == 0x70;
            else if ((to == 1 || to == 2) && at < 0x4000) amps[to][at] = what;
            else if (switches) ++outside;
            // The power stage may only come on once samples flow.
            if (at == 0x3430 && what && !set) ++loudEarly;
        }
        if (block == a14::kWire && r == 0x5024 && listens()) {
            const uint32_t id = stale ? (--stale, 15) : v >> 16 & 15;
            if ((v & 0xffff) == 0x3435) answers.push_back(id << 8 | (amps[v >> 20 & 15][0x3430] ? 0x0b : 0));
            else answers.push_back(id << 8 | (((v & 0xffff) ^ (v >> 20 & 15)) & 0xff));
        }
    }
    void sleepUs(uint32_t t) { us += t; }
};
