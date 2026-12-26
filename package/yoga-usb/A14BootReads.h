// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// macOS reads nearly the same parts of its system volume at every start, about 600 MB, half of the requests for 4 KB, and each time
// something waits for the drive. So the driver keeps a list of them in a file on the drive (a14-reads.bin, made by deploy-usb-root.ps1)
// and at the next start reads them ahead, in the order they were first needed but in large pieces. The data waits in memory until
// macOS asks for it. It goes through the same signature checks as data from the drive, and a wrong or missing list only costs time.
//
// The file is one block of Header and then the entries. An entry is 64 KB of the volume and which 4 KB blocks of it were asked for.
// Bus is the driver, or a model in tests/a14-boot-reads.cpp:
//   void lock(), unlock()                         a mutex of its own, held for microseconds
//   void *allocate(bytes), void free(p, bytes)    bytes is a power of two
//   bool load(block, count, to)                   up to 16 blocks of the root volume; others that wait for the drive get a turn
//   bool file(write, block, data, count)          the same for the list's file
//   bool sync()
//   uint32_t crc(data, bytes)
//   void report(entries, ok)                      after each time the list was saved
//   uint64_t now(), void sleep(ms)                us; sleep(0) lets the others go first
namespace a14 {

struct ReadsHeader {
    static constexpr uint32_t kFileBlocks = 64;
    char magic[8];          // A14READ1
    uint64_t sector;        // where the file is, so that a wrong boot argument cannot make the driver write elsewhere
    uint32_t blocks, count, crc, starts;
    bool valid(uint64_t at) const { return !__builtin_memcmp(magic, "A14READ1", 8) && sector == at && blocks == kFileBlocks; }
};

struct ReadsEntry {
    uint32_t chunk;
    uint16_t mask;
    uint8_t age;            // starts in a row that did not need it
    uint8_t zero;
};
static_assert(sizeof(ReadsEntry) == 8);

constexpr uint32_t kReadsSaves[] = {60, 120, 240};      // seconds; the last one ends it

template<class Bus>
class BootReads {
    static constexpr uint32_t kChunk = 16, kMost = (ReadsHeader::kFileBlocks - 1) * 4096 / sizeof(ReadsEntry);
    static constexpr uint32_t kRun = 256;                   // blocks, 1 MB
    static constexpr uint32_t kRuns = 1280;                 // no more than this many: 1.25 GB
    static constexpr uint32_t kWindow = 1024, kForget = 4;
    static constexpr uint32_t kMostChunks = 280000;         // 17 GB; the volume has 266512

    struct Place { uint32_t at; uint16_t first, count; };   // where an entry's blocks are in `runs`
    struct Tables {
        uint16_t seen[kMostChunks], where[kMostChunks];     // blocks asked for in this start; entry + 1 once it is in memory
        ReadsEntry list[kMost], next[kMost];
        Place place[kMost];
        uint32_t order[kMost];
        uint16_t turn[kWindow];
        uint8_t *runs[kRuns];
    };
    static constexpr uint32_t kTableBytes = 2 << 20;
    static_assert(sizeof(Tables) <= kTableBytes);

    Bus &bus;
    Tables *t = nullptr;
    ReadsHeader header = {};
    uint64_t begin = 0;                 // of the volume, blocks
    uint32_t chunks = 0, old = 0, fresh = 0, used = 0, users = 0;
    bool active = false;

    A14_USB_SMALL bool save() {
        // What this start needed, then what earlier ones did.
        uint32_t n = 0;
        bus.lock();
        const uint32_t now = fresh;
        for (; n < now; ++n) t->next[n] = {t->order[n], t->seen[t->order[n]], 0, 0};
        for (uint32_t i = 0; i < old && n < kMost; ++i) {
            const ReadsEntry &e = t->list[i];
            if (!t->seen[e.chunk] && e.age + 1u < kForget) t->next[n++] = {e.chunk, e.mask, uint8_t(e.age + 1), 0};
        }
        bus.unlock();
        ReadsHeader h = header;
        h.count = n;
        h.crc = bus.crc(t->next, n * sizeof(ReadsEntry));
        ++h.starts;
        // The header goes last. Power lost before that leaves a sum that is wrong, and the next start begins a new list.
        const uint32_t blocks = (n * sizeof(ReadsEntry) + 4095) / 4096;
        for (uint32_t b = 0; b < blocks; b += kChunk)
            if (!bus.file(true, 1 + b, reinterpret_cast<uint8_t *>(t->next) + b * 4096, blocks - b < kChunk ? blocks - b : kChunk)) return false;
        if (!bus.sync()) return false;
        uint8_t *page = reinterpret_cast<uint8_t *>(t->next);
        __builtin_memset(page, 0, 4096);
        __builtin_memcpy(page, &h, sizeof(h));
        saved = n;
        return bus.file(true, 0, page, 1) && bus.sync();
    }

    // One entry into memory: from its first block to its last, in one read.
    A14_USB_SMALL bool fetch(uint32_t index) {
        const ReadsEntry &e = t->list[index];
        bus.lock();
        const bool late = (e.mask & ~t->seen[e.chunk]) == 0;
        bus.unlock();
        if (late) { ++missed; return true; }
        const uint32_t first = __builtin_ctz(e.mask), count = 32 - __builtin_clz(e.mask) - first;
        if (used % kRun + count > kRun) used += kRun - used % kRun;
        const uint32_t run = used / kRun;
        if (run >= kRuns) return false;
        if (!t->runs[run] && !(t->runs[run] = static_cast<uint8_t *>(bus.allocate(kRun * 4096)))) return false;
        if (!bus.load(begin + uint64_t(e.chunk) * kChunk + first, count, t->runs[run] + used % kRun * 4096)) return false;
        bus.lock();
        t->place[index] = {used, uint16_t(first), uint16_t(count)};
        t->where[e.chunk] = uint16_t(index + 1);
        bus.unlock();
        used += count;
        fetched += count;
        ++parts;
        return true;
    }

    A14_USB_SMALL void ahead() {
        // A drive reads neighbours faster, so each part of the list goes in the order of the volume.
        for (uint32_t from = 0; from < old; from += kWindow) {
            const uint32_t n = old - from < kWindow ? old - from : kWindow;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t k = i;
                for (; k && t->list[from + t->turn[k - 1]].chunk > t->list[from + i].chunk; --k) t->turn[k] = t->turn[k - 1];
                t->turn[k] = uint16_t(i);
            }
            for (uint32_t i = 0; i < n; ++i) {
                if (!fetch(from + t->turn[i])) return;
                if (i % 4 == 3) bus.sleep(0);
            }
        }
    }

    A14_USB_SMALL void end() {
        bus.lock();
        __atomic_store_n(&active, false, __ATOMIC_RELAXED);
        bus.unlock();
        while (__atomic_load_n(&users, __ATOMIC_ACQUIRE)) bus.sleep(1);
        for (uint32_t i = 0; i < kRuns && t->runs[i]; ++i) bus.free(t->runs[i], kRun * 4096);
        bus.free(t, kTableBytes);
        t = nullptr;
    }

public:
    uint32_t parts = 0, fetched = 0, missed = 0, saved = 0;     // entries read ahead; their blocks; entries that came too late; new entries
    uint64_t given = 0, took = 0;                   // blocks that macOS got from memory; us to read all of the list

    constexpr explicit BootReads(Bus &b) : bus(b) {}
    uint32_t listed() const { return old; }

    // Before anything reads the volume. False: there is no list file, so do nothing.
    A14_USB_SMALL bool open(uint64_t sector, uint64_t first, uint64_t blocks) {
        chunks = uint32_t(blocks / kChunk);
        if (blocks / kChunk > kMostChunks || !(t = static_cast<Tables *>(bus.allocate(kTableBytes)))) return false;
        __builtin_memset(t, 0, sizeof(*t));
        uint8_t *bytes = reinterpret_cast<uint8_t *>(t->list);
        bool ok = bus.file(false, 0, bytes, 1);
        __builtin_memcpy(&header, bytes, sizeof(header));
        if (!ok || !header.valid(sector)) {
            bus.free(t, kTableBytes);
            t = nullptr;
            return false;
        }
        uint32_t n = header.count <= kMost ? header.count : 0;
        const uint32_t size = (n * sizeof(ReadsEntry) + 4095) / 4096;
        for (uint32_t b = 0; ok && b < size; b += kChunk) ok = bus.file(false, 1 + b, bytes + b * 4096, size - b < kChunk ? size - b : kChunk);
        if (!ok || bus.crc(bytes, n * sizeof(ReadsEntry)) != header.crc) n = 0;
        for (uint32_t i = 0; i < n; ++i) if (t->list[i].chunk >= chunks || !t->list[i].mask) n = 0;
        old = n;
        begin = first;
        __atomic_store_n(&active, true, __ATOMIC_RELEASE);
        return true;
    }

    // macOS wants these blocks. True: they were in memory, and are in `out` now. `again` is for a request that had to wait for the drive.
    bool take(uint64_t block, uint32_t count, uint8_t *out, bool again = false) {
        if (!__atomic_load_n(&active, __ATOMIC_ACQUIRE)) return false;
        bus.lock();
        if (!active) { bus.unlock(); return false; }
        const uint64_t from = block - begin;
        bool all = true;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t chunk = uint32_t((from + i) / kChunk), bit = (from + i) % kChunk;
            if (chunk >= chunks) { all = false; break; }    // the last few blocks, less than a chunk
            if (!again) {
                if (!t->seen[chunk]) {
                    if (fresh == kMost) { all = false; continue; }
                    t->order[fresh++] = chunk;
                }
                t->seen[chunk] |= 1u << bit;
            }
            const uint32_t index = t->where[chunk];
            if (!index || bit - t->place[index - 1].first >= t->place[index - 1].count) all = false;
        }
        if (all) __atomic_fetch_add(&users, 1, __ATOMIC_RELAXED);
        bus.unlock();
        if (!all) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const Place &p = t->place[t->where[(from + i) / kChunk] - 1];
            const uint32_t at = p.at + (from + i) % kChunk - p.first;
            __builtin_memcpy(out + i * 4096ull, t->runs[at / kRun] + at % kRun * 4096, 4096);
        }
        __atomic_fetch_add(&given, count, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&users, 1, __ATOMIC_RELEASE);
        return true;
    }

    // The thread. It starts with the machine.
    A14_USB_SMALL void run() {
        const uint64_t start = bus.now();
        ahead();
        __atomic_store_n(&took, bus.now() - start, __ATOMIC_RELEASE);
        for (uint32_t second : kReadsSaves) {
            while (bus.now() - start < second * 1000000ull) bus.sleep(500);
            const bool ok = save();
            bus.report(saved, ok);
            if (!ok) break;
        }
        end();
    }
};
}
