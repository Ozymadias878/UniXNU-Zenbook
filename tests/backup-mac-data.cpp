// The kernel's store (YogaDataStore.h) on a file, for tests/backup-mac-data.py.
//   backup-mac-data FILE fill SEED PAGES     writes and discards at random, as macOS would, and saves
//   backup-mac-data FILE dump OUT            opens the file as a start does, and writes a checksum of each page that is not the first disk's
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

struct IOLock {};
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *lock) { delete lock; }
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static void *IOMallocZero(size_t bytes) { return calloc(1, bytes); }
static void IOFree(void *p, size_t) { free(p); }
extern "C" void *yoga_ram_run_allocate(unsigned long bytes) { return aligned_alloc(bytes, bytes); }
extern "C" void yoga_ram_run_free(void *p, unsigned long) { free(p); }

#include "../package/yoga-usb/YogaDataStore.h"

static int file;
static constexpr uint64_t start = 8000 * 512;
uint64_t yogaStoreNow() { static uint64_t now; return ++now; }
uint32_t yogaStoreRestarts() { return 0; }
bool yogaStoreOpen(uint32_t &blocks, bool &enabled) {
    uint64_t head[3];
    enabled = pread(file, head, sizeof(head), start) == sizeof(head) && !memcmp(head, "YOGASTR1", 8);
    blocks = uint32_t(head[2]);
    return enabled;
}
bool yogaStoreIO(bool write, uint32_t block, uint8_t *data, uint32_t count) {
    const int64_t bytes = count * 4096ll, at = start + block * 4096ll;
    return (write ? pwrite(file, data, bytes, at) : pread(file, data, bytes, at)) == bytes;
}
bool yogaStoreSync() { return true; }

struct Seed {
    uint64_t bytes = 64ull << 30;
    uint8_t page[4096];
    const uint8_t *find(uint64_t index) const { return index % 1500 ? nullptr : page; }
};
struct Buffer {
    std::vector<uint8_t> data;
    uint64_t readBytes(uint64_t at, void *to, uint64_t bytes) { memcpy(to, &data[at], bytes); return bytes; }
    uint64_t writeBytes(uint64_t at, const void *from, uint64_t bytes) { memcpy(&data[at], from, bytes); return bytes; }
};

static bool fill(YogaDataStore &store, Seed &seed, uint32_t random, long left) {
    std::mt19937 next(random);
    bool full = false;
    while (left > 0) {
        const uint64_t page = uint64_t(next() % 4000) * 4000 + next() % 4000;
        const uint32_t count = 1 + next() % (next() % 3 ? 8 : 300);
        if (page + count > seed.bytes / 4096) continue;
        if (next() % 10 == 0) {
            store.discard(page * 4096, count * 4096ull);
            continue;
        }
        Buffer b;
        b.data.resize(count * 4096ull);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t kind = next() % 4;       // zeros, noise, or something that packs well
            for (uint32_t j = 0; j < 4096; j += 4) {
                const uint32_t word = kind == 0 ? 0 : kind == 1 ? next() : uint32_t(page) + i;
                memcpy(&b.data[i * 4096ull + j], &word, 4);
            }
        }
        if (store.transfer(seed, &b, true, page * 4096, b.data.size(), full) != b.data.size()) return false;
        left -= count;
        if (store.cached > 4096 && !store.commit()) return false;
    }
    return store.commit();
}

static bool dump(YogaDataStore &store, Seed &seed, FILE *out) {
    constexpr uint64_t leaf = 4096ull * YogaDataStore::leafPages;
    Buffer b;
    b.data.resize(leaf);
    bool full = false;
    for (uint32_t l = 0; l < store.leafCount; ++l) {
        const uint32_t *map = store.leaves[l].map;
        bool any = false;
        for (uint32_t i = 0; map && i < YogaDataStore::leafPages; ++i) any |= map[i] != 0;
        if (!any) continue;
        if (store.transfer(seed, &b, false, l * leaf, leaf, full) != leaf) return false;
        for (uint32_t i = 0; i < YogaDataStore::leafPages; ++i) {
            uint64_t sum = 1469598103934665603ull, word;
            for (uint32_t j = 0; j < 4096; j += 8) {
                memcpy(&word, &b.data[i * 4096ull + j], 8);
                sum = (sum ^ word) * 1099511628211ull;
                sum ^= sum >> 29;
            }
            if (map[i]) fprintf(out, "%u %016llx\n", l * YogaDataStore::leafPages + i, (unsigned long long)sum);
        }
    }
    return true;
}

int main(int count, char **args) {
    if (count < 4) return 2;
    file = open(args[1], O_RDWR);
    static Seed seed;
    memset(seed.page, 42, sizeof(seed.page));
    const uint8_t hash[32] = {9, 8, 7};
    static YogaDataStore store;
    if (store.open(seed, hash) != YogaDataStore::State::Ready || store.mended) return 1;
    printf("save %llu\n", (unsigned long long)store.generation);
    if (!strcmp(args[2], "fill")) return count < 5 || !fill(store, seed, uint32_t(atoi(args[3])), atol(args[4]));
    FILE *out = fopen(args[3], "w");
    const bool ok = out && dump(store, seed, out);
    return !ok | (out && fclose(out));
}
