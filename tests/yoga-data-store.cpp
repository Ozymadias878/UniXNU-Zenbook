// SPDX-License-Identifier: MIT
// The store of the Data disk against a drive that loses power: g++ -std=c++20 -fsanitize=address,undefined -I package/yoga-usb
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#undef assert
#define assert(x) ((x) ? (void)0 : (fprintf(stderr, "line %d: %s (seed %u)\n", __LINE__, #x, testSeed), abort()))
static unsigned testSeed;
static long allocated;
struct IOLock { std::mutex m; };
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) { l->m.lock(); }
static void IOLockUnlock(IOLock *l) { l->m.unlock(); }
static void *IOMallocZero(size_t n) { __atomic_add_fetch(&allocated, 1, 5); return calloc(1, n); }
static void IOFree(void *p, size_t) { __atomic_sub_fetch(&allocated, 1, 5); free(p); }
extern "C" void *yoga_ram_run_allocate(unsigned long n) {
    __atomic_add_fetch(&allocated, 1, 5);
    void *p = aligned_alloc(n, n);
    memset(p, 0xa5, n);     // not zeroed
    return p;
}
extern "C" void yoga_ram_run_free(void *p, unsigned long) { __atomic_sub_fetch(&allocated, 1, 5); free(p); }
#include "YogaDataStore.h"

using Block = std::array<uint8_t, 4096>;
// A drive with a volatile cache. Power loss keeps any subset of the 512-byte sectors written since the last sync.
struct Drive {
    std::vector<Block> media;
    std::multimap<uint32_t, Block> cache;
    std::mt19937 random;
    long untilFailure = -1;     // transfers and syncs until the drive stops answering
    bool dead = false, enabled = true;
    uint64_t writes = 0;
    std::function<void()> onWrite;  // runs once, before the next write
    uint32_t misread = 0;       // this block comes back wrong once
    long untilAway = -1;        // transfers and syncs until the drive is gone for a moment: the cache is lost, and the request itself works
    uint32_t restarts = 0;

    void lose() {
        for (auto &[block, data] : cache)
            for (unsigned sector = 0; sector < 8; ++sector)
                if (random() & 1) memcpy(media[block].data() + sector * 512, data.data() + sector * 512, 512);
        cache.clear();
    }
    bool answers() {
        if (untilAway >= 0 && !untilAway--) lose(), ++restarts;
        if (untilFailure > 0) --untilFailure;
        else if (!untilFailure) dead = true;
        return !dead;
    }
    void powerLoss() {
        lose();
        dead = false;
        untilFailure = untilAway = -1;
    }
} drive;
static std::mutex usb;     // the transport takes one request at a time
static std::atomic<uint64_t> now;
uint64_t yogaStoreNow() { return ++now; }
uint32_t yogaStoreRestarts() { return drive.restarts; }
bool yogaStoreOpen(uint32_t &blocks, bool &enabled) {
    blocks = drive.media.size();
    enabled = drive.enabled;
    return true;
}
bool yogaStoreIO(bool write, uint32_t block, uint8_t *data, uint32_t count) {
    assert(block && count && count <= 16 && block + count <= drive.media.size());
    if (write && drive.onWrite) std::exchange(drive.onWrite, nullptr)();
    std::lock_guard<std::mutex> hold(usb);
    if (!drive.answers()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        auto [from, to] = drive.cache.equal_range(block + i);
        if (write) {
            Block b;
            memcpy(b.data(), data + i * 4096, 4096);
            drive.cache.emplace(block + i, b);
            ++drive.writes;
        } else {
            memcpy(data + i * 4096, (from == to ? drive.media[block + i] : std::prev(to)->second).data(), 4096);
            if (drive.misread == block + i) data[i * 4096 + 9] ^= 4, drive.misread = 0;
        }
    }
    return true;
}
bool yogaStoreSync() {
    std::lock_guard<std::mutex> hold(usb);
    if (!drive.answers()) return false;
    for (auto &[block, data] : drive.cache) drive.media[block] = data;
    drive.cache.clear();
    return true;
}

struct Seed {
    uint64_t bytes;
    Block first;
    const uint8_t *find(uint64_t i) const { return i % 1500 ? nullptr : first.data(); }
};
struct Buffer {
    std::vector<uint8_t> data;
    uint64_t available = UINT64_MAX;
    uint64_t readBytes(uint64_t at, void *p, uint64_t n) {
        if (at >= available) return 0;
        if (n > available - at) n = available - at;
        memcpy(p, data.data() + at, n);
        return n;
    }
    uint64_t writeBytes(uint64_t at, const void *p, uint64_t n) {
        assert(at + n <= data.size());
        memcpy(data.data() + at, p, n);
        return n;
    }
};
static uint8_t hash[32] = {9, 8, 7};

// Every block is either free or reachable, once.
static void account(YogaDataStore &s) {
    std::vector<uint8_t> seen(s.blocks);
    uint32_t reached = YogaDataStore::firstBlock, pending = 0;
    auto reach = [&](uint32_t b) {
        if (b < YogaDataStore::firstBlock) return;
        assert(b < s.blocks && !seen[b] && s.bit(s.used, b) && !s.bit(s.left, b) && !s.bit(s.leaving, b));
        seen[b] = 1;
        ++reached;
    };
    for (uint32_t r = 0; r < s.rootCount; ++r) reach(s.roots[r].block);
    uint32_t held = 0;
    for (uint32_t l = 0; l < s.leafCount; ++l) {
        reach(s.leaves[l].ref.block);
        for (unsigned i = 0; s.leaves[l].map && i < 1024; ++i) reach(s.leaves[l].map[i]);
        assert(!s.leaves[l].going && !s.leaves[l].fresh == !s.leaves[l].freshCount);
        held += s.leaves[l].freshCount;
    }
    for (uint32_t w = 0; w < s.words(); ++w) {
        assert(!(s.left[w] & s.leaving[w]) && !((s.left[w] | s.leaving[w]) & ~s.used[w]));
        pending += __builtin_popcountll(s.left[w] | s.leaving[w]);
    }
    assert(held == s.cached && s.freeBlocks + reached + pending == s.blocks);
}

// The disk as the file system sees it. One number stands for the content of a 512-byte sector.
struct Model {
    static constexpr unsigned pages = 6000;
    std::vector<uint64_t> live, safe;                   // now, and at the last commit that worked
    std::vector<std::vector<uint64_t>> since;           // everything a sector has been since then
    std::vector<uint8_t> trimmed;                       // nothing is known of it until it is written
    const Seed &disk;
    explicit Model(const Seed &d) : live(pages * 8), safe(pages * 8), since(pages * 8), trimmed(pages * 8), disk(d) {
        for (unsigned s = 0; s < pages * 8; ++s) live[s] = safe[s] = disk.find(s / 8) ? 42 : 0;
    }
    static uint64_t value(const uint8_t *p) {
        uint64_t v;
        memcpy(&v, p, 8);
        for (unsigned i = 8; i < 512; i += 8) assert(!memcmp(p + i, p, 8));
        return v;
    }
    void committed() {
        safe = live;
        for (unsigned s = 0; s < pages * 8; ++s) {
            since[s].clear();
            if (trimmed[s]) since[s].push_back(0);
        }
    }
};

static void fuzz(unsigned seedNumber) {
    testSeed = seedNumber;
    std::mt19937 random(seedNumber);
    drive = {};
    drive.random.seed(seedNumber);
    drive.media.resize(3 + 2 * YogaDataStore::spareBlocks + 7000 + random() % 3000);
    static Seed disk;
    disk.bytes = uint64_t(64) << 30;
    uint64_t *words = reinterpret_cast<uint64_t *>(disk.first.data());
    for (unsigned i = 0; i < 512; ++i) words[i] = 42;
    Model model(disk);
    // Spread over the disk, in stretches that cross leaves and roots.
    auto where = [&](uint64_t sector) {
        const uint64_t stretch = sector / 8 / 1000;
        return ((stretch * 1000003 + sector / 8 % 1000) * 8 + sector % 8) * 512;
    };
    for (unsigned p = 0; p < Model::pages; ++p) for (unsigned s = 0; s < 8; ++s)
        model.live[p * 8 + s] = model.safe[p * 8 + s] = disk.find(where(p * 8) / 4096) ? 42 : 0;
    uint64_t next = 100;
    auto store = std::make_unique<YogaDataStore>();
    store->cacheLimit = 400 + random() % 4000;
    assert(store->open(disk, hash) == YogaDataStore::State::Ready);
    auto span = [&](unsigned &first, unsigned &count) {
        const unsigned stretch = random() % (Model::pages / 1000), page = random() % 1000;
        unsigned length = 1 + random() % (random() % 4 ? 12 : 700);
        if (length > 1000 - page) length = 1000 - page;
        first = (stretch * 1000 + page) * 8;
        count = length * 8;
        if (random() % 4 == 0) {
            const unsigned skip = random() % 8;
            first += skip;
            count -= skip + random() % (count - skip);
        }
    };
    auto check = [&](bool afterCrash) {
        Buffer b;
        for (unsigned s = 0; s < Model::pages * 8; s += 8000) {
            b.data.assign(8000 * 512, 0xee);
            bool full = false;
            assert(store->transfer(disk, &b, false, where(s), b.data.size(), full) == b.data.size());
            for (unsigned i = 0; i < 8000; ++i) {
                const uint64_t v = Model::value(b.data.data() + i * 512);
                const unsigned at = s + i;
                if (!afterCrash) {
                    assert(model.trimmed[at] || v == model.live[at]);
                    continue;
                }
                bool known = v == model.safe[at] || model.trimmed[at];
                for (uint64_t old : model.since[at]) known |= v == old;
                assert(known);
                model.live[at] = v;
                model.trimmed[at] = 0;
            }
        }
    };
    for (unsigned step = 0; step < 400; ++step) {
        unsigned first, count;
        span(first, count);
        const unsigned what = random() % 100;
        if (what < 55) {
            Buffer b;
            b.data.resize(count * 512);
            const bool zeros = random() % 8 == 0;
            for (unsigned i = 0; i < count; ++i) {
                const uint64_t v = zeros ? 0 : next++;
                for (unsigned k = 0; k < 64; ++k) memcpy(b.data.data() + i * 512 + k * 8, &v, 8);
            }
            bool full = false;
            const uint64_t before = store->failures;
            const uint64_t done = store->transfer(disk, &b, true, where(first), b.data.size(), full);
            assert(done == b.data.size() || full || drive.dead || store->failures != before);
            for (unsigned i = 0; i < count; ++i) {
                uint64_t v;
                memcpy(&v, b.data.data() + i * 512, 8);
                model.since[first + i].push_back(v);
                if (i < done / 512) {
                    model.live[first + i] = v;
                    model.trimmed[first + i] = 0;
                }
            }
        } else if (what < 65) {
            store->discard(where(first), count * 512ULL);
            for (unsigned i = (first + 7) / 8 * 8; i < (first + count) / 8 * 8; ++i) {
                model.trimmed[i] = 1;
                model.since[i].push_back(0);
            }
        } else if (what < 85) {
            // The drive can fail on the way. What it said is committed must be.
            if (random() % 3 == 0) drive.untilFailure = random() % 60;
            else if (random() % 3 == 0) drive.untilAway = random() % 60;
            const uint32_t torn = store->torn;
            const bool ok = store->commit();
            assert(ok || drive.dead || store->torn > torn);
            if (ok) model.committed();
            if (!drive.dead) drive.untilFailure = -1;
            drive.untilAway = -1;
            account(*store);
            if (!ok && random() % 2) {
                drive.dead = false;     // it recovers, with what it had
                drive.untilFailure = drive.untilAway = -1;
                assert(store->commit());
                model.committed();
                account(*store);
            }
        } else if (what < 90 && !drive.dead) check(false);
        if (drive.dead || random() % 25 == 0) {
            if (!drive.dead && random() % 2) {      // in the middle of a commit
                drive.untilFailure = random() % 40;
                if (store->commit()) model.committed();
            }
            store->release();
            assert(!allocated);
            drive.powerLoss();
            store = std::make_unique<YogaDataStore>();
            store->cacheLimit = 400 + random() % 4000;
            assert(store->open(disk, hash) == YogaDataStore::State::Ready);
            account(*store);
            check(true);
            for (auto &s : model.since) s.clear();
            model.safe = model.live;
        }
    }
    store->release();
    assert(!allocated);
}

// What must not be replaced: another seed's data, and a damaged file. And a file that is too small fills up without harm.
// A page that comes while a commit writes: the commit's map of that leaf does not have it, the next one's must.
static void duringCommit(const Seed &disk, YogaDataStore &s) {
    bool full = false;
    Buffer b;
    const uint64_t at = 5ULL << 30;
    auto put = [&](unsigned page, uint8_t with) {
        b.data.assign(4096, with);
        assert(s.transfer(disk, &b, true, at + page * 4096, 4096, full) == 4096);
    };
    assert(s.open(disk, hash) == YogaDataStore::State::Ready);
    put(0, 1);
    put(1, 2);
    assert(s.commit());
    put(0, 3);
    drive.onWrite = [&] { put(1, 4); };
    assert(s.commit() && !drive.onWrite && s.commit());
    account(s);
    s.release();
    assert(s.open(disk, hash) == YogaDataStore::State::Ready && !s.mended);
    for (unsigned page = 0; page < 2; ++page) {
        assert(s.transfer(disk, &b, false, at + page * 4096, 4096, full) == 4096 && b.data[0] == 3 + page);
    }
    s.release();
}

// What builds before a14-usb-20 could leave behind: a block two pages have, or a page and a map.
static void givenTwice(const Seed &disk, YogaDataStore &s) {
    using State = YogaDataStore::State;
    using Ref = YogaDataStore::Ref;
    using Super = YogaDataStore::Super;
    bool full = false;
    Buffer b;
    const uint64_t at = 6ULL << 30;     // leaf 1536
    assert(s.open(disk, hash) == State::Ready);
    for (unsigned i = 0; i < 6; ++i) {
        b.data.assign(4096, 10 + i);
        assert(s.transfer(disk, &b, true, at + i * 4096, 4096, full) == 4096);
    }
    assert(s.commit());
    const uint32_t leaf = s.leaves[1536].ref.block, root = s.roots[3].block, super = 1 + s.generation % 2;
    s.release();
    const auto before = drive.media;
    auto change = [&](unsigned page, uint32_t block) {
        uint32_t *map = reinterpret_cast<uint32_t *>(drive.media[leaf].data());
        map[page] = block;
        reinterpret_cast<Ref *>(drive.media[root].data())[0].crc = YogaDataStore::crc32(map, 4096);
        Super &top = *reinterpret_cast<Super *>(drive.media[super].data());
        top.root[3].crc = YogaDataStore::crc32(drive.media[root].data(), 4096);
        top.crc = YogaDataStore::crc32(&top, offsetof(Super, crc));
        return map[0];
    };
    const uint32_t first = change(4, reinterpret_cast<const uint32_t *>(before[leaf].data())[0]);
    change(5, leaf);
    assert(first == reinterpret_cast<const uint32_t *>(before[leaf].data())[0]);
    for (unsigned start = 0; start < 2; ++start) {
        assert(s.open(disk, hash) == State::Ready && s.mended == (start ? 0 : 2) && !s.skipped.generation);
        account(s);
        for (unsigned i = 0; i < 5; ++i) {
            assert(s.transfer(disk, &b, false, at + i * 4096, 4096, full) == 4096 && b.data[9] == (i == 4 ? 10 : 10 + i));
        }
        if (!start) {       // each can change without the other
            b.data.assign(4096, 10);
            assert(s.commit() && s.transfer(disk, &b, true, at + 4 * 4096, 4096, full) == 4096);
        }
        assert(s.commit() && s.commit());
        account(s);
        s.release();
    }
    drive.media = before;
    change(4, static_cast<uint32_t>(drive.media.size()));
    assert(s.open(disk, hash) == State::Ready && s.skipped.fault == YogaDataStore::PageOutside);   // the save before
    s.release();
    drive.media = before;
}

// A drive that lost some of the last commit after all: the disk is as the commit before left it, and goes on from there.
static void lostWrites(const Seed &disk, YogaDataStore &s) {
    using State = YogaDataStore::State;
    bool full = false;
    Buffer b;
    auto fill = [&](uint8_t with) {
        b.data.assign(4096 * 3000, with);
        assert(s.transfer(disk, &b, true, 1ULL << 30, b.data.size(), full) == b.data.size() && s.commit());
    };
    auto holds = [&](uint8_t what) {
        b.data.assign(4096 * 3000, 0);
        assert(s.transfer(disk, &b, false, 1ULL << 30, b.data.size(), full) == b.data.size());
        for (uint8_t c : b.data) assert(c == what);
    };
    assert(s.open(disk, hash) == State::Ready && !s.skipped.generation);
    fill(6);
    const auto before = drive.media;
    fill(7);
    const uint64_t generation = s.generation;
    std::vector<uint32_t> maps = {s.roots[0].block};
    for (uint32_t l = 256; l < 259; ++l) maps.push_back(s.leaves[l].ref.block);
    s.release();
    const auto after = drive.media;
    for (uint32_t block : maps) {
        drive.media = after;
        drive.misread = block;          // only the reading was wrong
        assert(s.open(disk, hash) == State::Ready && s.generation == generation && s.skipped.generation == generation);
        assert(!drive.misread);
        account(s);
        holds(7);
        s.release();
        drive.media[block] = before[block];
        assert(s.open(disk, hash) == State::Ready && s.generation == generation - 1 && s.skipped.generation == generation);
        assert(s.skipped.block == block);
        account(s);
        holds(6);
        fill(8);
        s.release();
        assert(s.open(disk, hash) == State::Ready && s.generation == generation && !s.skipped.generation);
        account(s);
        holds(8);
        s.release();
        assert(!allocated);
    }
    // Both commits hurt: the file is left alone.
    drive.media = after;
    for (unsigned i = 3; i < drive.media.size(); ++i) drive.media[i][8] ^= 1;
    const auto hurt = drive.media;
    assert(s.open(disk, hash) == State::Damaged && !allocated && drive.media == hurt);
    drive.media = after;
}
static void edges() {
    drive = {};
    drive.media.resize(3 + 2 * YogaDataStore::spareBlocks + 3000);
    static Seed disk;
    disk.bytes = uint64_t(64) << 30;
    disk.first.fill(1);
    bool full = false;
    Buffer b;
    b.data.assign(4096 * 1024, 5);
    YogaDataStore s;
    using State = YogaDataStore::State;
    drive.enabled = false;
    assert(s.open(disk, hash) == State::Off && !allocated);
    drive.enabled = true;
    assert(s.open(disk, hash) == State::Ready && s.commit() && !drive.writes);
    assert(s.transfer(disk, &b, true, disk.bytes - b.data.size(), b.data.size(), full) == b.data.size());
    assert(!s.transfer(disk, &b, true, disk.bytes - 512, 1024, full) && !s.transfer(disk, &b, false, UINT64_MAX, 1, full));
    assert(s.commit() && s.generation == 1);
    b.available = 5000;
    assert(s.transfer(disk, &b, true, 4096, 8192, full) == 4096 && !full);
    b.available = UINT64_MAX;
    uint64_t at = 1ULL << 30;
    while (!full) at += s.transfer(disk, &b, true, at, b.data.size(), full);
    assert(s.full && at > (1ULL << 30) + 25 * b.data.size());
    assert(s.commit());
    account(s);
    s.discard(1ULL << 30, at - (1ULL << 30));
    full = false;
    assert(s.commit() && s.transfer(disk, &b, true, 1ULL << 30, b.data.size(), full) == b.data.size() && !full);
    assert(s.commit());
    account(s);
    s.release();
    hash[3] ^= 1;
    assert(s.open(disk, hash) == State::Foreign && !allocated);
    hash[3] ^= 1;
    auto kept = drive.media;
    for (unsigned i = 1; i < 3; ++i) drive.media[i][100] ^= 1;
    assert(s.open(disk, hash) == State::Damaged && !allocated);
    drive.media = kept;
    assert(s.open(disk, hash) == State::Ready);
    s.release();
    lostWrites(disk, s);
    duringCommit(disk, s);
    givenTwice(disk, s);
}

// However much is written at once, only so much waits for the drive. A drive that fails loses nothing.
static void bounded() {
    drive = {};
    drive.media.resize(3 + 2 * YogaDataStore::spareBlocks + 40000);
    static Seed disk;
    disk.bytes = uint64_t(64) << 30;
    YogaDataStore s;
    assert(s.open(disk, hash) == YogaDataStore::State::Ready);
    Buffer b;
    bool full = false;
    const auto write = [&](unsigned at, unsigned count, uint8_t value) {
        b.data.assign(count * 4096, value);
        return s.transfer(disk, &b, true, at * 4096ULL, b.data.size(), full) == b.data.size() && !full;
    };
    for (unsigned n = 0; n < 32; ++n) {
        assert(write(n * 1000, 1000, n + 1));
        assert(s.cached < s.slowAt + 256);
    }
    assert(s.commits >= 32000 / (s.slowAt + 256));
    const uint64_t before = s.commits;
    drive.dead = true;
    for (unsigned n = 0; n < 20; ++n) assert(write(n * 1000, 1000, n + 101));
    assert(s.commits == before && s.cached >= 20000);
    drive.dead = false;
    drive.untilFailure = -1;
    assert(s.commit() && !s.cached);
    s.release();
    assert(s.open(disk, hash) == YogaDataStore::State::Ready && !s.mended);
    for (unsigned n = 0; n < 32; ++n) {
        b.data.assign(1000 * 4096, 0);
        assert(s.transfer(disk, &b, false, n * 1000 * 4096ULL, b.data.size(), full) == b.data.size());
        for (const uint8_t byte : b.data) assert(byte == (n < 20 ? n + 101 : n + 1));
    }
    s.release();
    assert(!allocated);
}

// Requests go on while a commit runs.
static void threads() {
    drive = {};
    drive.media.resize(3 + 2 * YogaDataStore::spareBlocks + 20000);
    static Seed disk;
    disk.bytes = uint64_t(64) << 30;
    YogaDataStore s;
    s.cacheLimit = 3000;
    s.slowAt = 400;
    assert(s.open(disk, hash) == YogaDataStore::State::Ready);
    bool stop = false;
    std::thread commits([&] { while (!__atomic_load_n(&stop, 5)) s.commit(); });
    std::vector<std::thread> users;
    std::vector<uint8_t> wanted[3];
    for (unsigned t = 0; t < 3; ++t) users.emplace_back([&, t] {
        std::mt19937 random(t);
        std::vector<uint8_t> &want = wanted[t];
        want.resize(2000);
        Buffer b;
        for (unsigned step = 0; step < 6000; ++step) {
            const unsigned page = random() % 1990, count = 1 + random() % 10;
            const uint64_t at = ((t * 3000ULL) + page) * 4096;
            b.data.resize(count * 4096);
            bool full = false;
            if (random() % 2) {
                for (unsigned i = 0; i < count; ++i) memset(b.data.data() + i * 4096, want[page + i] = random(), 4096);
                assert(s.transfer(disk, &b, true, at, b.data.size(), full) == b.data.size());
            } else {
                assert(s.transfer(disk, &b, false, at, b.data.size(), full) == b.data.size());
                for (unsigned i = 0; i < b.data.size(); ++i) assert(b.data[i] == want[page + i / 4096]);
            }
        }
    });
    for (auto &u : users) u.join();
    __atomic_store_n(&stop, true, 5);
    commits.join();
    assert(s.commit());
    account(s);
    s.release();
    assert(s.open(disk, hash) == YogaDataStore::State::Ready && !s.mended);
    account(s);
    for (unsigned t = 0; t < 3; ++t) {
        Buffer b;
        b.data.resize(2000 * 4096);
        bool full = false;
        assert(s.transfer(disk, &b, false, t * 3000ULL * 4096, b.data.size(), full) == b.data.size());
        for (unsigned i = 0; i < b.data.size(); ++i) assert(b.data[i] == wanted[t][i / 4096]);
    }
    s.release();
    assert(!allocated);
}

int main(int argc, char **argv) {
    const unsigned first = argc > 1 ? atoi(argv[1]) : 1, count = argc > 2 ? atoi(argv[2]) : 40;
    edges();
    puts("Data store edges PASS");
    bounded();
    puts("Data store bounded PASS");
    if (argc < 4) {
        threads();
        puts("Data store threads PASS");
    }
    for (unsigned i = 0; i < count; ++i) fuzz(first + i);
    printf("Data store power loss PASS (%u runs of 400 steps)\n", count);
}
