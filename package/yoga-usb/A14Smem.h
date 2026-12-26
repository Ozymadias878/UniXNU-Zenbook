// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Reads of the memory the laptop's processors share (SMEM), adapted from UniXNU-sheng QcomSmem.c and QcomSmp2p.c. Nothing here writes.
// Memory::read(offset) reads one aligned 32-bit word. Every offset comes from another processor, so each is checked before it is used.
namespace a14 {
template<class Memory>
class Smem {
    static constexpr uint32_t kTable = 0x434f5424, kPart = 0x54525024, kCanary = 0xa5a5, kPage = 0x1000;  // "$TOC", "$PRT"
    const Memory &memory;
    uint32_t size, base = 0, bytes = 0, line = 0;
    uint32_t at(uint32_t offset) const { return memory.read(base + offset); }
public:
    struct Item { uint32_t id, offset, bytes; };  // offset from the start of the shared memory
    enum Problem { Fine, NoTable, NoPartition, BadPartition, BadItem };

    Smem(const Memory &m, uint32_t s) : memory(m), size(s) {}

    // The partition the two hosts share (0xfffe twice: the one for everybody).
    Problem open(uint16_t host, uint16_t remote) {
        if (size < 2 * kPage || size % kPage) return NoTable;
        const uint32_t table = size - kPage;
        if (memory.read(table) != kTable || memory.read(table + 4) != 1) return NoTable;
        const uint32_t count = memory.read(table + 8);
        if (count > (kPage - 32) / 48) return NoTable;
        for (uint32_t e = table + 32; e < table + 32 + 48 * count; e += 48) {
            const uint32_t offset = memory.read(e), length = memory.read(e + 4), hosts = memory.read(e + 12);
            if (!offset || !length) continue;
            if (hosts != (host | uint32_t(remote) << 16) && hosts != (remote | uint32_t(host) << 16)) continue;
            if (offset % 8 || length % 4 || length < 64 || offset > table || length > table - offset) return BadPartition;
            base = offset;
            bytes = length;
            line = memory.read(e + 16);
            if (!line) line = 8;
            if (line & (line - 1) || line > kPage) return BadPartition;
            const uint32_t low = at(12), high = at(16);
            if (at(0) != kPart || at(4) != hosts || at(8) != length || low < 32 || low > high || high > length) return BadPartition;
            return Fine;
        }
        return NoPartition;
    }

    // Calls each(Item) for every item: the uncached ones grow up from the header, the cached ones down from the end.
    template<class Each> Problem items(Each each) const {
        const uint32_t low = at(12), high = at(16);
        for (uint32_t e = 32; e < low;) {
            if (e % 4 || low - e < 16) return BadItem;
            const uint32_t head = at(e), length = at(e + 4), pads = at(e + 8), front = pads >> 16, back = pads & 0xffff;
            if ((head & 0xffff) != kCanary || front > low - e - 16 || length > low - e - 16 - front || back > length) return BadItem;
            each(Item{head >> 16, base + e + 16 + front, length - back});
            e += 16 + front + length;
        }
        const uint32_t header = (16 + line - 1) & ~(line - 1);
        for (uint32_t end = bytes; end > high;) {
            if (end % 4 || end - high < header) return BadItem;
            const uint32_t e = end - header, head = at(e), length = at(e + 4), back = at(e + 8) & 0xffff;
            if ((head & 0xffff) != kCanary || length > e - high || back > length) return BadItem;
            each(Item{head >> 16, base + e - length, length - back});
            end = e - length;
        }
        return Fine;
    }

    Item find(uint16_t id) const {
        Item found = {};
        items([&](const Item &item) { if (item.id == id && !found.offset && item.offset % 4 == 0) found = item; });
        return found;
    }

    // An SMP2P item: the named 32-bit states one processor shows another. Calls each(name, value), and returns their number, or -1.
    template<class Each> int states(const Item &item, Each each) const {
        if (!item.offset || item.bytes < 20 || memory.read(item.offset) != 0x504d5324) return -1;  // "$SMP"
        const uint32_t count = memory.read(item.offset + 12) >> 16;
        if (count > 16 || item.bytes < 20 + 20 * count) return -1;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t entry = item.offset + 20 + 20 * i;
            char name[17] = {};
            for (unsigned c = 0; c < 16; ++c) {
                const char byte = char(memory.read(entry + (c & ~3u)) >> 8 * (c % 4));
                if (!byte) break;
                name[c] = byte >= 32 && byte < 127 ? byte : '.';
            }
            each(name, memory.read(entry + 16));
        }
        return int(count);
    }
};
}  // namespace a14
