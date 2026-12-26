// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// What the full audio processor image needs before it runs, without the hardware itself: its files, and the mailbox of the power
// controller. Adapted from UniXNU-sheng QcomMdt.c and QcomQmp.c.
namespace a14 {

inline uint32_t word(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

// a14-adsp.bin, which tools/deploy-usb-root.ps1 makes from the files in Windows: a page of header, then the processor's device tree
// image and its program, each from a page's start. Header: "A14ADSP1", bytes of the tree image, bytes of the program, CRC-32 of all after the
// page, and a mark: the kernel writes 1 to the drive right before it stops the small image, and 0 once the drive is back. A start that
// finds 1 leaves the audio processor alone, so one that never came back costs one restart. The script clears it for a new version.
struct AdspFiles {
    static constexpr uint32_t kPage = 4096, kMost = 64u << 20;
    static constexpr uint32_t kMarkAt = 20;
    uint32_t treeBytes = 0, programBytes = 0, crc = 0;
    bool marked = false;
    static uint32_t whole(uint32_t bytes) { return (bytes + kPage - 1) & ~(kPage - 1); }
    bool open(const uint8_t *header) {
        static const char magic[] = "A14ADSP1";
        for (unsigned i = 0; i < 8; ++i) if (header[i] != uint8_t(magic[i])) return false;
        treeBytes = word(header + 8);
        programBytes = word(header + 12);
        crc = word(header + 16);
        marked = word(header + kMarkAt) != 0;
        return treeBytes >= 52 && programBytes >= 52 && treeBytes <= kMost && programBytes <= kMost;
    }
    uint32_t bytes() const { return kPage + whole(treeBytes) + whole(programBytes); }  // with the header
    const uint8_t *tree(const uint8_t *file) const { return file + kPage; }
    const uint8_t *program(const uint8_t *file) const { return tree(file) + whole(treeBytes); }
};

// A signed image: an ELF file whose program headers name the pieces, the hashes among them. open() checks every piece against the file and
// against the memory at [base, base + room), so that what follows needs no checks.
struct SignedImage {
    struct Piece { uint32_t at, from, bytes, room; };  // where in the memory, where in the file, bytes in the file and in memory
    const uint8_t *file = nullptr;
    uint32_t headers = 0, count = 0, headBytes = 0, hashFrom = 0, hashBytes = 0, low = ~0u, high = 0;
    bool movable = false;

    uint32_t field(uint32_t i, unsigned f) const { return word(file + headers + 32 * i + 4 * f); }  // type, offset, va, pa, filesz, memsz, flags
    bool loads(uint32_t i) const { return field(i, 0) == 1 && field(i, 5) && (field(i, 6) >> 24 & 7) != 2; }
    Piece piece(uint32_t i) const { return {field(i, 3) - low, field(i, 1), field(i, 4), field(i, 5)}; }
    uint32_t span() const { return ((high + 4095) & ~4095u) - low; }
    uint32_t metaBytes() const { return headBytes + hashBytes; }

    bool open(const uint8_t *data, uint32_t bytes, uint32_t base, uint32_t room) {
        file = data;
        if (bytes < 52 || word(data) != 0x464c457f || data[4] != 1 || data[5] != 1) return false;
        headers = word(data + 28);
        count = data[44] | data[45] << 8;
        if ((data[42] | data[43] << 8) != 32 || !count || count > 128 || headers > bytes || 32 * count > bytes - headers) return false;
        // The first header stands for the file's own headers.
        headBytes = field(0, 4);
        if (field(0, 0) == 1 || headBytes > bytes || headBytes < headers + 32 * count) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t from = field(i, 1), size = field(i, 4), at = field(i, 3), memory = field(i, 5);
            if ((field(i, 6) >> 24 & 7) == 2 && !hashBytes) { hashFrom = from; hashBytes = size; }
            if (!loads(i)) continue;
            if (size > memory || from > bytes || size > bytes - from || memory > ~at) return false;
            if (field(i, 6) & 1u << 27) movable = true;
            if (at < low) low = at;
            if (at + memory > high) high = at + memory;
        }
        if (!hashBytes || hashFrom > bytes || hashBytes > bytes - hashFrom || low >= high) return false;
        // An image that can't move has to be built for this memory.
        return high <= ~4095u && span() <= room && (movable || low == base);
    }
};

// The mailbox of the always-on processor (AOSS QMP), which has to know that the audio processor will run. Io: read(word), write(word,
// value), ring(), wait() for a millisecond. The words: 0 magic, 1 version, 3 to 8 its side, 9 to 14 ours (link, its ack, channel, its
// ack, mailbox size, mailbox offset).
template<class Io>
struct PowerMailbox {
    static constexpr uint32_t kUp = 0xffff, kMessage = 0x64, kBytes = 0x400;
    Io &io;
    uint32_t box = 0;
    explicit constexpr PowerMailbox(Io &i) : io(i) {}
    bool until(uint32_t at, uint32_t value) {
        for (unsigned ms = 0; ms < 1000; ++ms) {
            if (io.read(at) == value) return true;
            io.wait();
        }
        return false;
    }
    bool open() {
        if (io.read(0) != 0x4d41494c || io.read(1) != 1) return false;
        const uint32_t size = io.read(13), at = io.read(14);
        if (at % 4 || at < 0x3c || at > kBytes || size > kBytes - at || size < kMessage + 4) return false;
        box = at / 4;
        // The laptop's firmware may have left it open.
        if (io.read(9) == kUp && io.read(10) == kUp && io.read(11) == kUp && io.read(5) == kUp && io.read(12) == kUp) return true;
        io.write(4, io.read(3));
        io.write(9, kUp); io.ring();
        if (!until(10, kUp)) return false;
        io.write(11, kUp); io.ring();
        if (!until(5, kUp)) return false;
        io.write(6, kUp); io.ring();
        return until(12, kUp);
    }
    bool send(const char *text) {
        uint32_t words[kMessage / 4] = {};
        for (unsigned n = 0; text[n]; ++n) {
            if (n >= kMessage - 1) return false;
            words[n / 4] |= uint32_t(uint8_t(text[n])) << 8 * (n % 4);
        }
        if (!box || io.read(box)) return false;
        for (unsigned i = 0; i < kMessage / 4; ++i) io.write(box + 1 + i, words[i]);
        io.write(box, kMessage); io.ring();
        if (until(box, 0)) return true;
        io.write(box, 0);
        return false;
    }
};
// Our half of the state exchange with the processor (SMP2P): the item with our states, and the answers it waits for when it starts again.
// The full image never said that it was ready without them (a14-usb-27). As Linux's smp2p.c. Memory: read(offset), write(offset, value);
// both items are 340 bytes. Words: magic, version and features, who from and to, room and number of states, flags; then the states.
template<class Memory>
struct StateTalk {
    static constexpr uint32_t kWords = 5, kBytes = 340;
    Memory &memory;
    const uint32_t out, in;  // offsets of our item and of the processor's
    uint32_t seen[kWords] = {};
    StateTalk(Memory &m, uint32_t ourItem, uint32_t itsItem) : memory(m), out(ourItem), in(itsItem) {}
    // While nobody listens: our item from new, with the one state the processor looks for. Its own item is left alone, because it goes on
    // from what is there.
    void begin() {
        for (uint32_t at = 0; at < kBytes; at += 4) memory.write(out + at, 0);
        static const char name[16] = {'m', 'a', 's', 't', 'e', 'r', '-', 'k', 'e', 'r', 'n', 'e', 'l'};
        for (uint32_t i = 0; i < 4; ++i) memory.write(out + 20 + 4 * i, word(reinterpret_cast<const uint8_t *>(name) + 4 * i));
        memory.write(out, 0x504d5324);
        memory.write(out + 8, 2u << 16);
        memory.write(out + 12, 1u << 16 | 16);
        const uint32_t version = memory.read(in + 4) & 0xff;
        memory.write(out + 4, 1u << 8 | (version == 1 ? 1 : 2));
        for (uint32_t i = 0; i < kWords; ++i) seen[i] = memory.read(in + 4 * i);
    }
    // Answers a change in the processor's item. Returns whether there was one: then ring its bell.
    bool answer() {
        bool changed = false;
        for (uint32_t i = 0; i < kWords; ++i) {
            const uint32_t now = memory.read(in + 4 * i);
            changed |= now != seen[i];
            seen[i] = now;
        }
        const uint32_t version = seen[1] & 0xff;
        if (!changed || seen[0] != 0x504d5324 || !version || version > 2) return false;
        const uint32_t features = seen[1] >> 8 & 1;  // the only one there is: answer a restart
        memory.write(out + 4, features << 8 | version);
        // It turns its bit 0 over when it has started again, and we answer in bit 1.
        if (features) memory.write(out + 16, (seen[4] & 1) << 1);
        return true;
    }
};
}  // namespace a14
