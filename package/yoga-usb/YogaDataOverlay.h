// SPDX-License-Identifier: MIT
#pragma once

// Wired memory aligned to its own size, not zeroed. The kernel takes it from
// the kernel map (a14-memory-report.patch).
extern "C" void *yoga_ram_run_allocate(unsigned long bytes);
extern "C" void yoga_ram_run_free(void *run, unsigned long bytes);

// Pages of the RAM disk. The zones are the wrong place for them: a zone submap
// has 2.4 GiB of addresses, a quarter of them guard pages, and a zone that
// finds no more addresses panics ("zone map exhausted ... likely due to memory
// leak"). These come in 1 MiB runs. A freed page is used again, and a run
// without a page in use goes back to the VM.
struct YogaPagePool {
    static constexpr unsigned long pageSize = 4096, runSize = 1UL << 20;
    static constexpr uint32_t usable = runSize / pageSize - 1;
    // The first page of a run describes it.
    struct Run {
        Run *next, *prev;       // runs with a free page
        void *freed;            // linked through the first word of each page
        uint32_t used, fresh;   // pages in use, and the first never used
    };
    static_assert(sizeof(Run) <= pageSize, "run header");
    Run *open = nullptr, *spare = nullptr;
    uint64_t runs = 0;

    void link(Run *run) {
        run->prev = nullptr;
        run->next = open;
        if (open) open->prev = run;
        open = run;
    }
    void unlink(Run *run) {
        if (run->prev) run->prev->next = run->next;
        else open = run->next;
        if (run->next) run->next->prev = run->prev;
    }
    void *allocate() {
        Run *run = open;
        if (!run) {
            run = spare;
            spare = nullptr;
            if (!run) {
                run = static_cast<Run *>(yoga_ram_run_allocate(runSize));
                if (!run) return nullptr;
                *run = {};
                run->fresh = 1;
                ++runs;
            }
            link(run);
        }
        void *page = run->freed;
        if (page) run->freed = *static_cast<void **>(page);
        else page = reinterpret_cast<uint8_t *>(run) + pageSize * run->fresh++;
        if (++run->used == usable) unlink(run);
        return page;
    }
    void release(void *page) {
        Run *run = reinterpret_cast<Run *>(reinterpret_cast<uintptr_t>(page) & ~(runSize - 1));
        if (run->used == usable) link(run);
        *static_cast<void **>(page) = run->freed;
        run->freed = page;
        if (--run->used) return;
        unlink(run);
        trim();
        spare = run;
    }
    void trim() {
        if (!spare) return;
        yoga_ram_run_free(spare, runSize);
        spare = nullptr;
        --runs;
    }
};

// Serialized by NativeRamBlock::gate. Three 9-bit indices cover up to 512 GiB.
// All pages, including page tables, count against the wired memory budget.
struct YogaDataOverlay {
    static constexpr uint64_t pageSize = 4096;
    uint64_t limit = 2048ULL * 1024 * 1024;
    struct Leaf { uint8_t *page[512]; };
    struct Branch { Leaf *leaf[512]; };
    Branch *root[512] = {};
    YogaPagePool pool;
    uint64_t resident = 0, discarded = 0;
    bool reported = false;

    void *take() {
        void *page = resident < limit ? pool.allocate() : nullptr;
        if (page) resident += pageSize;
        return page;
    }
    void give(void *page) {
        pool.release(page);
        resident -= pageSize;
    }
    template<class T> bool ensure(T *&ptr) {
        static_assert(sizeof(T) == pageSize, "expected one memory page");
        if (ptr) return true;
        void *page = take();
        if (!page) return false;
        memset(page, 0, pageSize);
        ptr = static_cast<T *>(page);
        return true;
    }
    static bool blank(const void *page) {
        const uint64_t *word = static_cast<const uint64_t *>(page);
        for (unsigned i = 0; i < pageSize / sizeof(*word); ++i) if (word[i]) return false;
        return true;
    }

    template<class Seed, class Descriptor>
    uint64_t transfer(Seed &seed, Descriptor *buffer, bool write, uint64_t offset,
                      uint64_t length, bool &noMemory) {
        static const uint8_t zero[pageSize] = {};
        if (offset >= seed.bytes || length > seed.bytes - offset ||
            seed.bytes > (1ULL << 39)) return 0;
        uint64_t done = 0;
        while (done < length) {
            const uint64_t pos = offset + done, index = pos / pageSize;
            const unsigned skip = pos % pageSize;
            uint64_t n = pageSize - skip;
            if (n > length - done) n = length - done;
            Branch *&branch = root[index >> 18];
            const unsigned mid = (index >> 9) & 511, last = index & 511;
            if (write && (!ensure(branch) || !ensure(branch->leaf[mid]))) {
                noMemory = true;
                break;
            }
            Leaf *leaf = branch ? branch->leaf[mid] : nullptr;
            uint8_t *page = leaf ? leaf->page[last] : nullptr;
            const uint8_t *base = page ? page : seed.find(index);
            uint64_t got;
            if (write) {
                if (!page) {
                    page = static_cast<uint8_t *>(take());
                    if (!page) {
                        noMemory = true;
                        break;
                    }
                    if (n != pageSize) memcpy(page, base ? base : zero, pageSize);
                    got = buffer->readBytes(done, page + skip, n);
                    if (got > n) got = 0;
                    if (n == pageSize) memcpy(page + got, (base ? base : zero) + got, pageSize - got);
                    leaf->page[last] = page;
                } else {
                    got = buffer->readBytes(done, page + skip, n);
                }
                // Zeros that hide no page of the seed need no memory.
                if (blank(page) && !seed.find(index)) {
                    give(page);
                    leaf->page[last] = nullptr;
                }
            } else {
                got = buffer->writeBytes(done, (base ? base : zero) + skip, n);
            }
            if (got > n) break;
            done += got;
            if (got != n) break;
        }
        return done;
    }

    // The file system no longer needs these bytes. Only whole pages go. Such a
    // page reads as the seed or as zeros, and nothing may rely on either.
    template<class Seed>
    void discard(Seed &seed, uint64_t offset, uint64_t length) {
        if (offset >= seed.bytes || length > seed.bytes - offset ||
            seed.bytes > (1ULL << 39)) return;
        uint64_t index = (offset + pageSize - 1) / pageSize;
        const uint64_t end = (offset + length) / pageSize;
        while (index < end) {
            Branch *branch = root[index >> 18];
            if (!branch) {
                index = ((index >> 18) + 1) << 18;
                continue;
            }
            Leaf *&leaf = branch->leaf[(index >> 9) & 511];
            uint64_t stop = ((index >> 9) + 1) << 9;
            if (!leaf) {
                index = stop;
                continue;
            }
            if (stop > end) stop = end;
            bool any = false;
            for (; index < stop; ++index) {
                uint8_t *&page = leaf->page[index & 511];
                if (!page) continue;
                give(page);
                page = nullptr;
                discarded += pageSize;
                any = true;
            }
            if (any && blank(leaf)) {
                give(leaf);
                leaf = nullptr;
            }
        }
    }

    void clear() {
        for (auto &branch : root) {
            if (!branch) continue;
            for (auto leaf : branch->leaf) {
                if (!leaf) continue;
                for (auto page : leaf->page) if (page) give(page);
                give(leaf);
            }
            give(branch);
            branch = nullptr;
        }
        pool.trim();
        discarded = 0;
        reported = false;
    }
};
