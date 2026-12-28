// SPDX-License-Identifier: MIT
// Host test of the read-ahead at the start (package/yoga-usb/A14BootReads.h), with a drive in memory and several readers at once.
// g++ -std=c++20 -pthread -I package/yoga-usb tests/a14-boot-reads.cpp -o /tmp/a14-boot-reads && /tmp/a14-boot-reads
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>
#define A14_USB_SMALL __attribute__((noinline))
#include "A14BootReads.h"

constexpr uint64_t kFirst = 1000, kBlocks = 700007, kFileSector = 5000000;     // the volume ends in part of a chunk

// What block `b` of the volume holds.
void fill(uint64_t b, uint8_t *to) { for (uint32_t i = 0; i < 4096; i += 8) { const uint64_t v = b * 0x9e3779b97f4a7c15 + i; memcpy(to + i, &v, 8); } }

struct Drive {
    std::vector<uint8_t> list = std::vector<uint8_t>(64 * 4096);
    std::mutex mutex, wire;
    std::set<void *> memory;
    std::atomic<uint64_t> clock{0};
    uint64_t loads = 0, blocks = 0, writes = 0;
    int writesLeft = -1;            // the power goes after this many
    int loadsLeft = -1, memoryLeft = -1;
    std::atomic<bool> hold{true};   // the clock waits for the readers
    void lock() { mutex.lock(); }
    void unlock() { mutex.unlock(); }
    void *allocate(uint32_t n) {
        if (!memoryLeft) return nullptr;
        if (memoryLeft > 0) --memoryLeft;
        void *p = aligned_alloc(n, n);
        memset(p, 0xa5, n);
        memory.insert(p);
        return p;
    }
    void free(void *p, uint32_t n) { assert(memory.erase(p)); memset(p, 0x5a, n); ::free(p); }
    bool load(uint64_t block, uint32_t count, uint8_t *to) {
        assert(count && count <= 16 && block >= kFirst && block + count <= kFirst + kBlocks);
        if (!loadsLeft) return false;
        if (loadsLeft > 0) --loadsLeft;
        std::lock_guard g(wire);
        for (uint32_t i = 0; i < count; ++i) fill(block + i, to + i * 4096);
        ++loads; blocks += count;
        return true;
    }
    bool file(bool write, uint32_t block, uint8_t *data, uint32_t count) {
        assert(count && count <= 16 && block + count <= 64);
        if (write) {
            if (!writesLeft) return false;
            if (writesLeft > 0) --writesLeft;
            ++writes;
            memcpy(list.data() + block * 4096, data, count * 4096);
        } else memcpy(data, list.data() + block * 4096, count * 4096);
        return true;
    }
    bool sync() { return true; }
    void report(uint32_t, bool) {}
    uint32_t crc(const void *data, uint32_t n) {
        uint32_t c = ~0u;
        for (uint32_t i = 0; i < n; ++i) { c ^= static_cast<const uint8_t *>(data)[i]; for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ c >> 1 : c >> 1; }
        return ~c;
    }
    uint64_t now() { return ++clock; }       // never the same time twice: start() waits for `took`, which must not stay 0
    void sleep(uint32_t ms) { if (!ms) return; if (hold) std::this_thread::yield(); else clock += ms * 1000; }
};

void format(Drive &d) {
    a14::ReadsHeader h = {{'A','1','4','R','E','A','D','1'}, kFileSector, 64, 0, 0, 0};
    memset(d.list.data(), 0, d.list.size());
    memcpy(d.list.data(), &h, sizeof(h));
}

struct Request { uint64_t block; uint32_t count; };
struct Result { uint64_t hits = 0, all = 0; uint32_t listed = 0, parts = 0; };

// One start of the machine. With `first`, the read-ahead is done before anything asks.
Result start(Drive &d, const std::vector<Request> &wanted, bool first, unsigned readers = 1) {
    a14::BootReads<Drive> reads(d);
    Result r;
    d.clock = 0;
    d.hold = true;
    if (!reads.open(kFileSector, kFirst, kBlocks)) { assert(d.memory.empty()); return r; }
    r.listed = reads.listed();
    std::thread worker([&] { reads.run(); });
    if (first) while (!d.hold.load() || (reads.listed() && !__atomic_load_n(&reads.took, __ATOMIC_ACQUIRE) && ++d.clock)) std::this_thread::yield();
    std::atomic<size_t> at{0};
    std::atomic<uint64_t> hits{0};
    std::vector<std::thread> macos;
    for (unsigned k = 0; k < readers; ++k) macos.emplace_back([&] {
        std::vector<uint8_t> out(4096 * 300), right(4096);
        for (size_t i; (i = at++) < wanted.size();) {
            const Request &q = wanted[i];
            if (reads.take(q.block, q.count, out.data()) || reads.take(q.block, q.count, out.data(), true)) {
                ++hits;
                for (uint32_t b = 0; b < q.count; ++b) { fill(q.block + b, right.data()); assert(!memcmp(out.data() + b * 4096, right.data(), 4096)); }
            }
            if (i == wanted.size() / 2 && readers > 1) d.hold = false;      // it also ends while they read
        }
    });
    for (auto &m : macos) m.join();
    d.hold = false;
    worker.join();
    assert(d.memory.empty());
    static uint8_t page[4096];
    assert(!reads.take(kFirst, 1, page));
    r.hits = hits; r.all = wanted.size(); r.parts = reads.parts;
    return r;
}

int main() {
    std::mt19937 random(1);
    std::vector<Request> boot;
    for (unsigned i = 0; i < 9000; ++i) {
        const uint32_t count = random() % 3 ? 1 : 1 + random() % 40;
        boot.push_back({kFirst + random() % (kBlocks - 7 - count), count});
    }
    boot.push_back({kFirst + kBlocks - 1, 1});          // in the part of a chunk at the end: never kept
    boot.push_back({kFirst + kBlocks - 10, 10});
    Drive d;

    // A file that is not ours stays as it is.
    assert(start(d, boot, false).listed == 0 && d.writes == 0);
    format(d);
    a14::BootReads<Drive> elsewhere(d);
    assert(!elsewhere.open(kFileSector + 8, kFirst, kBlocks) && d.memory.empty());

    // The first start writes the list, the second one gets everything from memory, whatever the order.
    Result r = start(d, boot, false);
    assert(!r.listed && !r.hits && d.writes);
    r = start(d, boot, true);
    assert(r.listed && r.hits == r.all - 2);
    const uint32_t whole = r.listed;
    const uint64_t one = d.loads;
    std::shuffle(boot.begin(), boot.end(), random);
    r = start(d, boot, true);
    assert(r.listed == whole && r.hits == r.all - 2 && d.loads - one == r.parts);

    // Eight readers while it reads ahead, and while it ends.
    for (unsigned i = 0; i < 8; ++i) {
        r = start(d, boot, false, 8);
        assert(r.listed == whole);
        // Where the end came first, the rest was not asked for and has aged. A full start makes it young again.
        r = start(d, boot, true);
        assert(r.listed == whole);
    }

    // What macOS stops asking for goes after four starts.
    const std::vector<Request> less(boot.begin(), boot.begin() + 100);
    for (unsigned i = 0; i < 4; ++i) { r = start(d, less, true); assert(r.listed == whole && r.hits >= 98); }
    r = start(d, less, true);
    assert(r.listed && r.listed < 2000);
    start(d, boot, false);

    // Power lost at any write: the next start reads nothing wrong, and the one after it is right again.
    const auto good = d.list;
    for (int left = 0; left < 8; ++left) {
        d.list = good;
        d.writesLeft = left;
        start(d, less, false);
        d.writesLeft = -1;
        start(d, boot, true);
        r = start(d, boot, true);
        assert(r.hits == r.all - 2);
    }
    // Damage anywhere in the list, or a header that promises too much.
    d.list = good;
    d.list[5 * 4096 + 77] ^= 4;
    assert(start(d, less, true).listed == 0);
    d.list = good;
    const uint32_t many = 1u << 30;
    memcpy(d.list.data() + 20, &many, 4);
    assert(start(d, less, true).listed == 0);

    // No memory, or a drive that stops answering, only end the read-ahead.
    d.list = good;
    for (int left : {0, 1, 5}) { d.memoryLeft = left; start(d, boot, false); }
    d.memoryLeft = -1;
    d.loadsLeft = 50;
    r = start(d, boot, true);
    d.loadsLeft = -1;
    assert(r.parts == 50);

    // A start that reads more than the list can hold.
    std::vector<Request> huge;
    for (uint64_t b = 0; b + 4 < kBlocks; b += 5) huge.push_back({kFirst + b, 1});
    d.list = good;
    format(d);
    start(d, huge, false);
    r = start(d, huge, true);
    assert(r.listed == 32256 && r.hits > r.all / 2 && r.hits < r.all);
    printf("PASS: %u parts listed for %zu requests, %llu of %llu large-start requests from memory\n", whole, boot.size(),
           (unsigned long long)r.hits, (unsigned long long)r.all);
}
