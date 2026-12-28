// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>

// Requests to the power controller (RPMh), as Linux's rpmh-rsc.c sends them: supplies, voltage levels and bus clocks. They take turns, as
// they share one slot. Window is a mapped register block with open, read and write.
inline volatile uint32_t a14RpmhTaken = 0;
template<class Window>
class A14Rpmh {
    const char *who;
    Window db, rsc;
    // The command database: 8 slave records of 16 bytes at 8, entries of 24 bytes from 144 (name, priorities, address, aux length and offset).
    bool find(const char *name, uint32_t &address, uint32_t aux[2], uint32_t *list = nullptr, uint32_t *bytes = nullptr) const {
        uint32_t want[2] = {};
        for (unsigned i = 0; name[i] && i < 8; ++i) want[i / 4] |= uint32_t(uint8_t(name[i])) << (8 * (i % 4));
        if (db.read(4) != 0x0c0330db) return false;
        for (uint32_t s = 0; s < 8; ++s) {
            const uint32_t head = db.read(8 + 16 * s), rest = db.read(12 + 16 * s);
            if (!(head & 0xffff)) break;
            for (uint32_t i = 0; i < rest >> 16; ++i) {
                const uint32_t at = 144 + (head >> 16) + 24 * i;
                if (at + 24 > 0x20000) return false;
                if (db.read(at) != want[0] || db.read(at + 4) != want[1]) continue;
                address = db.read(at + 16);
                const uint32_t data = 144 + (rest & 0xffff) + (db.read(at + 20) >> 16);
                if (list) *list = data;
                if (bytes) *bytes = db.read(at + 20) & 0xffff;
                if ((db.read(at + 20) & 0xffff) >= 8 && data + 8 <= 0x20000 && !(data & 3)) {aux[0] = db.read(data); aux[1] = db.read(data + 4);}
                return address != 0;
            }
        }
        return false;
    }
    void send(uint32_t address, uint32_t value) const {
        while (__atomic_exchange_n(&a14RpmhTaken, 1u, __ATOMIC_ACQUIRE)) IOSleep(1);
        const bool v3 = (rsc.read(0) >> 16 & 0xff) >= 3;
        const uint32_t tcs = 0xd00 + 672 * 2, control = tcs + (v3 ? 0x24 : 0x14);
        rsc.write(control, 0);
        rsc.write(0xd00 + 8, 1u << 2);
        rsc.write(tcs + (v3 ? 0x34 : 0x30), 0x10108);
        rsc.write(tcs + (v3 ? 0x38 : 0x34), address);
        rsc.write(tcs + (v3 ? 0x3c : 0x38), value);
        rsc.write(tcs + (v3 ? 0x20 : 0x10), 1);
        rsc.write(tcs + (v3 ? 0x2c : 0x1c), 1);
        rsc.write(control, 1u << 16);
        rsc.write(control, 1u << 16 | 1u << 24);
        IOSleep(2);
        rsc.write(0xd00 + 8, 1u << 2);
        rsc.write(control, 0);
        rsc.write(tcs + (v3 ? 0x2c : 0x1c), 0);
        __atomic_store_n(&a14RpmhTaken, 0u, __ATOMIC_RELEASE);
    }
public:
    explicit constexpr A14Rpmh(const char *name) : who(name) {}
    bool open() {return db.open(0x81c60000, 0x20000) && rsc.open(0x17520000, 0x2000);}
    bool rail(const char *name, uint32_t millivolts) const {
        uint32_t address = 0, aux[2] = {};
        const bool found = find(name, address, aux);
        if (found) {
            send(address + 8, 7);            // high power mode
            send(address, millivolts);
            send(address + 4, 1);
        }
        IOLog("%s: supply %s %u mV address=%x\n", who, name, millivolts, address);
        return found;
    }
    // A clock of the crystal's buffers on its way out of the chip.
    bool buffer(const char *name) const {
        uint32_t address = 0, aux[2] = {};
        const bool found = find(name, address, aux);
        if (found) send(address + 4, 1);
        IOLog("%s: clock %s address=%x\n", who, name, address);
        return found;
    }
    // Off again, for a supply that feeds one thing only.
    bool railOff(const char *name) const {
        uint32_t address = 0, aux[2] = {};
        const bool found = find(name, address, aux);
        if (found) send(address + 4, 0);
        IOLog("%s: supply %s off address=%x\n", who, name, address);
        return found;
    }
    // The voltage of the logic that PCIe4 is in: the first level from "turbo" (384) on, which is above what the link needs (256).
    void level(const char *name) const {
        uint32_t address = 0, aux[2] = {}, list = 0, bytes = 0, index = 0, value = 0;
        if (!find(name, address, aux, &list, &bytes) || (list & 3) || bytes > 64 || list + bytes > 0x20000) return;
        for (uint32_t i = 0; i < bytes / 2; ++i) {
            const uint32_t v = db.read((list + 2 * i) & ~3u) >> (i & 1 ? 16 : 0) & 0xffff;
            if (i && !v) break;
            index = i; value = v;
            if (v >= 384) break;
        }
        if (value >= 256) send(address, index);
        IOLog("%s: voltage %s address=%x level %u (%u)\n", who, name, address, index, value);
    }
    // A voltage of at least `want` (Linux's level numbers: 64 low, 256 nominal), or with want 0 no vote at all. This is the vote of this
    // processor only, and it replaces the earlier one.
    bool floor(const char *name, uint32_t want) const {
        uint32_t address = 0, aux[2] = {}, list = 0, bytes = 0, index = 0, value = 0;
        if (!find(name, address, aux, &list, &bytes) || (list & 3) || bytes > 64 || list + bytes > 0x20000) {
            IOLog("%s: voltage %s is not in the list\n", who, name);
            return false;
        }
        for (uint32_t i = 0; want && i < bytes / 2; ++i) {
            const uint32_t v = db.read((list + 2 * i) & ~3u) >> (i & 1 ? 16 : 0) & 0xffff;
            if (i && !v) break;
            index = i; value = v;
            if (v >= want) break;
        }
        const bool found = value >= want;
        if (found) send(address, index);
        IOLog("%s: voltage %s address=%x at least %u: level %u (%u) sent=%u\n", who, name, address, want, index, value, unsigned(found));
        return found;
    }
    // A bus clock: vote = ceil(ceil(kBps * width / 16) * 1000 / unit), as icc-rpmh.c counts it, for the average and the peak.
    bool bus(const char *name, uint64_t kBps) const {
        uint32_t address = 0, aux[2] = {}, vote = 0x400;
        const bool found = find(name, address, aux);
        if (aux[0] && (aux[1] & 0xffff)) {
            const uint64_t x = ((kBps * (aux[1] & 0xffff) + 15) / 16 * 1000 + aux[0] - 1) / aux[0];
            vote = x < 1 ? 1 : x > 0x3fff ? 0x3fff : uint32_t(x);
        }
        if (found) send(address, 1u << 30 | 1u << 29 | vote << 14 | vote);
        IOLog("%s: bus %s address=%x unit=%u width=%u vote=%x\n", who, name, address, aux[0], aux[1] & 0xffff, vote);
        return found;
    }
};
