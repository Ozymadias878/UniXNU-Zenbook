// SPDX-License-Identifier: MIT
#pragma once

#include "YogaDataOverlay.h"

// The changed pages of the Data disk, kept in one contiguous file on the USB drive (deploy-usb.ps1 makes it).
// The disk is larger than the file: a page takes space only once it has been written, wherever there is room.
//
//   block 0        the anchor, written by Windows (yogaStoreOpen checks it)
//   blocks 1, 2    superblocks. The valid one with the higher generation counts.
//   the rest       pages, leaves (where 1024 pages are) and roots (where 512 leaves are), in any order
//
// Nothing a superblock can reach is ever overwritten. A commit writes the new pages, then the leaves and roots
// that changed, all to free blocks; when those have reached the drive, the other superblock. Only when that has
// too are the blocks it replaced free. So whatever moment the power goes, the disk is as some commit left it,
// and a commit holds everything written before it began. The file system's synchronize is a commit.
//
// That needs a drive that keeps what it says it has kept. If a part of the last commit is missing after all, the
// one before it is still complete, because nothing it reaches was free yet, and the disk goes on from there.
//
// A drive that was away for a moment can have lost what it had taken but not yet kept, and no later request says so. So a commit
// that sees the connection start again in its course counts as failed, and the next one writes all of it once more.
//
// Between commits, new pages are in memory. That joins small writes into long ones, which a flash drive needs.
bool yogaStoreOpen(uint32_t &blocks, bool &enabled);
bool yogaStoreIO(bool write, uint32_t block, uint8_t *data, uint32_t count);    // up to 16 blocks
bool yogaStoreSync();
uint32_t yogaStoreRestarts();                                                   // how often the connection to the drive was made again
uint64_t yogaStoreNow();                                                        // microseconds

struct YogaDataStore {
    static constexpr uint32_t pageSize = 4096, batch = 16, leafPages = 1024, rootLeaves = 512, maxRoots = 500;
    static constexpr uint32_t onSeed = 0, onZero = 1;   // what a leaf says of a page with no block
    static constexpr uint32_t firstBlock = 3;
    static constexpr uint32_t commitPages = 16 * 256;       // start a commit at 16 MiB of new pages
    static constexpr uint64_t commitAfter = 5000000;        // or when the oldest is 5 seconds old
    static constexpr uint32_t spareBlocks = 32768;          // for the leaves and roots of a commit

    struct Ref { uint32_t block, crc; };
    struct Super {
        uint8_t magic[8];
        uint64_t generation, pages, blocks;
        uint8_t seed[32];
        uint32_t roots, reserved;
        Ref root[maxRoots];
        uint32_t unused, crc;
    };
    static_assert(sizeof(Super) <= pageSize && sizeof(Super) > pageSize - 32, "superblock");
    struct Pages { uint8_t *page[leafPages]; };
    struct Leaf {
        uint32_t *map;          // null: every page is the seed's
        Pages *fresh, *going;   // pages in memory: new ones, and those the running commit writes
        uint32_t freshCount, goingCount;
        Ref ref;
        bool dirty, sent;       // the map differs from ref; the running commit wrote it
    };
    enum class State { Off, Ready, Foreign, Damaged, Failed };

    State state = State::Off;
    uint32_t blocks = 0, pages = 0, leafCount = 0, rootCount = 0, freeBlocks = 0, cursor = firstBlock;
    uint32_t cached = 0, cacheLimit = 131072;   // pages in memory
    // From here on a request that writes waits for a commit first. A sync waits for the running commit and its own, so this
    // bounds it: with 511 MiB waiting it took 11 s, and Control Center lost its volume display.
    uint32_t slowAt = 32 * 256;
    uint64_t generation = 0, oldest = 0;
    uint64_t commits = 0, commitTime = 0, longestCommit = 0, pagesWritten = 0, mapsWritten = 0, failures = 0, readFailures = 0;
    bool full = false;
    // Why the newest commit was not used: what was wrong (Fault), its root or leaf, the block, and the commit's number.
    enum Fault : uint32_t { None, RootTwice, RootRead, RootSum, RootExtra, LeafTwice, LeafRead, LeafSum, LeafMemory, PageTwice, PageOutside };
    struct { Fault fault; uint32_t index, block; uint64_t generation; } skipped = {};
    uint32_t mended = 0;    // pages whose block something else had too
    uint32_t connection = 0, torn = 0;  // yogaStoreRestarts() when the running commit began; commits given up because it changed
    uint8_t seedHash[32] = {};
    Leaf *leaves = nullptr;
    Ref *roots = nullptr;
    // used: blocks not to write to. leaving: replaced since the last commit began. left: replaced before that.
    uint64_t *used = nullptr, *leaving = nullptr, *left = nullptr;
    uint8_t *stage = nullptr, *readStage = nullptr;
    YogaPagePool pool;
    IOLock *lock = nullptr;         // everything here
    IOLock *committing = nullptr;   // one commit at a time, taken before lock

    uint32_t words() const { return (blocks + 63) / 64; }
    static bool bit(const uint64_t *map, uint32_t i) { return map[i / 64] >> (i % 64) & 1; }
    static void set(uint64_t *map, uint32_t i) { map[i / 64] |= 1ULL << (i % 64); }

    static uint32_t crc32(const void *data, uint32_t bytes) {
        static const uint32_t table[16] = {
            0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
            0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
        const uint8_t *p = static_cast<const uint8_t *>(data);
        uint32_t crc = ~0u;
        while (bytes--) {
            crc ^= *p++;
            crc = crc >> 4 ^ table[crc & 15];
            crc = crc >> 4 ^ table[crc & 15];
        }
        return ~crc;
    }

    // ---- Opening ----

    bool allocate(uint64_t diskBytes) {
        pages = static_cast<uint32_t>(diskBytes / pageSize);
        leafCount = (pages + leafPages - 1) / leafPages;
        rootCount = (leafCount + rootLeaves - 1) / rootLeaves;
        lock = IOLockAlloc();
        committing = IOLockAlloc();
        leaves = static_cast<Leaf *>(IOMallocZero(leafCount * sizeof(Leaf)));
        roots = static_cast<Ref *>(IOMallocZero(rootCount * sizeof(Ref)));
        used = static_cast<uint64_t *>(IOMallocZero(words() * 8ULL));
        leaving = static_cast<uint64_t *>(IOMallocZero(words() * 8ULL));
        left = static_cast<uint64_t *>(IOMallocZero(words() * 8ULL));
        stage = static_cast<uint8_t *>(IOMallocZero(batch * pageSize));
        readStage = static_cast<uint8_t *>(IOMallocZero(batch * pageSize));
        return lock && committing && leaves && roots && used && leaving && left && stage && readStage;
    }

    bool claim(uint32_t block) {
        if (block < firstBlock || block >= blocks || bit(used, block)) return false;
        set(used, block);
        --freeBlocks;
        return true;
    }

    State bad(Fault fault, uint32_t index, uint32_t block) {
        skipped.fault = fault;
        skipped.index = index;
        skipped.block = block;
        return fault == RootRead || fault == LeafRead || fault == LeafMemory ? State::Failed : State::Damaged;
    }

    // As before the first load.
    void clear() {
        for (uint32_t l = 0; l < leafCount; ++l) {
            for (uint32_t i = 0; leaves[l].fresh && i < leafPages; ++i) drop(leaves[l].fresh, leaves[l].freshCount, i);
            if (leaves[l].map) pool.release(leaves[l].map);
            leaves[l] = {};
        }
        oldest = 0;
        mended = 0;
        memset(roots, 0, rootCount * sizeof(Ref));
        memset(used, 0, words() * 8ULL);
        for (uint32_t i = 0; i < firstBlock; ++i) set(used, i);
        for (uint32_t i = blocks; i < words() * 64; ++i) set(used, i);
        freeBlocks = blocks - firstBlock;
    }

    State load(const Super &super) {
        for (uint32_t r = 0; r < rootCount; ++r) {
            roots[r] = super.root[r];
            if (!roots[r].block) continue;
            if (!claim(roots[r].block)) return bad(RootTwice, r, roots[r].block);
            if (!yogaStoreIO(false, roots[r].block, stage, 1)) return bad(RootRead, r, roots[r].block);
            if (crc32(stage, pageSize) != roots[r].crc) return bad(RootSum, r, roots[r].block);
            const Ref *refs = reinterpret_cast<const Ref *>(stage);
            for (uint32_t i = 0; i < rootLeaves; ++i) {
                const uint32_t at = r * rootLeaves + i;
                if (at < leafCount) leaves[at].ref = refs[i];
                else if (refs[i].block) return bad(RootExtra, r, roots[r].block);
            }
        }
        // A commit writes its leaves in order, so the next ones are often in the same read.
        uint32_t first = 0, count = 0;
        for (uint32_t l = 0; l < leafCount; ++l) {
            Leaf &leaf = leaves[l];
            const uint32_t block = leaf.ref.block;
            if (!block) continue;
            if (!claim(block)) return bad(LeafTwice, l, block);
            if (block < first || block >= first + count) {
                first = block;
                count = blocks - block < batch ? blocks - block : batch;
                if (!yogaStoreIO(false, first, stage, count)) return bad(LeafRead, l, block);
            }
            const uint8_t *bytes = stage + (block - first) * pageSize;
            if (crc32(bytes, pageSize) != leaf.ref.crc) return bad(LeafSum, l, block);
            if (!(leaf.map = static_cast<uint32_t *>(pool.allocate()))) return bad(LeafMemory, l, block);
            memcpy(leaf.map, bytes, pageSize);
        }
        for (uint32_t l = 0; l < leafCount; ++l) {
            Leaf &leaf = leaves[l];
            for (uint32_t i = 0; leaf.map && i < leafPages; ++i) {
                const uint32_t block = leaf.map[i];
                if (block == onSeed || block == onZero || (l * leafPages + i < pages && claim(block))) continue;
                if (l * leafPages + i >= pages || block >= blocks) return bad(PageOutside, l, block);
                if (!mend(leaf, i)) return bad(PageTwice, l, block);
            }
        }
        return State::Ready;
    }

    // A block that something else has too. Builds before a14-usb-20 could leave that behind: a map that was not written
    // again kept a block that was given away. The page gets a copy of its own, so that the block can be freed once.
    // One of the two has the wrong content, but refusing the disk for that would lose everything else.
    bool mend(Leaf &leaf, uint32_t i) {
        if (mended == 4096 || !yogaStoreIO(false, leaf.map[i], readStage, 1)) return false;
        uint8_t *page = static_cast<uint8_t *>(pool.allocate());
        if (page && !leaf.fresh) leaf.fresh = static_cast<Pages *>(IOMallocZero(sizeof(Pages)));
        if (!page || !leaf.fresh) {
            if (page) pool.release(page);
            return false;
        }
        memcpy(page, readStage, pageSize);
        leaf.fresh->page[i] = page;
        ++leaf.freshCount;
        ++cached;
        ++mended;
        leaf.map[i] = onZero;
        leaf.dirty = true;
        if (!oldest) oldest = yogaStoreNow();
        return true;
    }

    State loadSlot(uint32_t slot, uint64_t wanted, const uint8_t hash[32]) {
        static Super super;     // too large for the stack; the disk is opened once
        if (!yogaStoreIO(false, slot, stage, 1)) return bad(RootRead, 0, slot);
        memcpy(&super, stage, sizeof(super));
        if (crc32(&super, offsetof(Super, crc)) != super.crc || super.generation != wanted) return bad(RootSum, 0, slot);
        if (super.pages != pages || super.blocks != blocks || super.roots != rootCount || memcmp(super.seed, hash, 32))
            return State::Foreign;
        generation = wanted;
        return load(super);
    }

    // Off: this drive has no such file. Any other state but Ready: the file is left as it is.
    template<class Seed> State open(const Seed &disk, const uint8_t hash[32]) {
        bool enabled = false;
        if (!yogaStoreOpen(blocks, enabled)) return state = State::Failed;
        if (!enabled) return state = State::Off;
        if (blocks <= firstBlock + 2 * spareBlocks || disk.bytes / pageSize > uint64_t(maxRoots) * rootLeaves * leafPages)
            return state = State::Failed;
        memcpy(seedHash, hash, sizeof(seedHash));
        if (!allocate(disk.bytes)) {
            release();
            return state = State::Failed;
        }
        clear();

        // The two commits a superblock is left of, the newer one first.
        struct Found { uint64_t generation; uint32_t slot; } commit[2] = {};
        uint32_t found = 0;
        bool blank = false, damaged = false;
        for (uint32_t slot = 1; slot <= 2; ++slot) {
            if (!yogaStoreIO(false, slot, stage, 1)) {
                release();
                return state = State::Failed;
            }
            const Super &seen = *reinterpret_cast<const Super *>(stage);
            if (YogaDataOverlay::blank(stage)) blank = true;
            else if (memcmp(seen.magic, "YOGASUP1", 8) || crc32(&seen, offsetof(Super, crc)) != seen.crc) damaged = true;
            else {
                if (found && seen.generation > commit[0].generation) commit[1] = commit[0], commit[0] = {seen.generation, slot};
                else commit[found] = {seen.generation, slot};
                ++found;
            }
        }
        State result = State::Ready;
        skipped = {};
        // Each commit gets a second reading, in case it was the reading that went wrong.
        for (uint32_t attempt = 0; attempt < 2 * found; ++attempt) {
            const Found &from = commit[attempt / 2];
            if (attempt) clear();
            result = loadSlot(from.slot, from.generation, hash);
            if (result == State::Ready || result == State::Foreign) break;
            if (!skipped.generation) skipped.generation = from.generation;
        }
        if (!found && damaged && !blank) result = State::Damaged;   // a first commit that was cut short leaves one blank
        if (result != State::Ready) release();
        return state = result;
    }

    void release() {
        for (uint32_t l = 0; leaves && l < leafCount; ++l) {
            for (uint32_t i = 0; i < leafPages; ++i) {
                drop(leaves[l].fresh, leaves[l].freshCount, i);
                drop(leaves[l].going, leaves[l].goingCount, i);
            }
            if (leaves[l].map) pool.release(leaves[l].map);
        }
        pool.trim();
        if (leaves) IOFree(leaves, leafCount * sizeof(Leaf));
        if (roots) IOFree(roots, rootCount * sizeof(Ref));
        if (used) IOFree(used, words() * 8ULL);
        if (leaving) IOFree(leaving, words() * 8ULL);
        if (left) IOFree(left, words() * 8ULL);
        if (stage) IOFree(stage, batch * pageSize);
        if (readStage) IOFree(readStage, batch * pageSize);
        if (lock) IOLockFree(lock);
        if (committing) IOLockFree(committing);
        leaves = nullptr;
        roots = nullptr;
        used = leaving = left = nullptr;
        stage = readStage = nullptr;
        lock = committing = nullptr;
        cached = 0;
        state = State::Off;
    }

    // ---- With lock held ----

    uint8_t *inMemory(const Leaf &leaf, uint32_t i) const {
        if (leaf.fresh && leaf.fresh->page[i]) return leaf.fresh->page[i];
        return leaf.going ? leaf.going->page[i] : nullptr;
    }
    void drop(Pages *&held, uint32_t &count, uint32_t i) {
        if (!held || !held->page[i]) return;
        pool.release(held->page[i]);
        held->page[i] = nullptr;
        --cached;
        if (--count) return;
        IOFree(held, sizeof(Pages));
        held = nullptr;
    }
    bool ensureMap(Leaf &leaf) {
        if (leaf.map) return true;
        leaf.map = static_cast<uint32_t *>(pool.allocate());
        if (leaf.map) memset(leaf.map, 0, pageSize);
        return leaf.map;
    }
    void leave(uint64_t *when, uint32_t block) { if (block >= firstBlock) set(when, block); }

    // The page reads as zeros from now on.
    void forget(Leaf &leaf, uint32_t i) {
        drop(leaf.fresh, leaf.freshCount, i);
        drop(leaf.going, leaf.goingCount, i);
        if (leaf.map[i] == onZero) return;
        leave(leaving, leaf.map[i]);
        leaf.map[i] = onZero;
        leaf.dirty = true;
        if (!oldest) oldest = yogaStoreNow();
    }

    // Up to `want` free blocks in a row. It fills groups of 64 that were all free, which keeps writes long, and
    // takes single blocks only when there is no such group left.
    uint32_t take(uint32_t want, uint32_t &got) {
        got = 0;
        if (!freeBlocks) return 0;
        if (cursor >= blocks || bit(used, cursor) || (cursor % 64 == 0 && used[cursor / 64])) {
            const uint32_t count = words(), from = cursor < blocks ? cursor / 64 : 0;
            uint32_t found = count;
            for (uint32_t n = 0; n < count && found == count; ++n) if (!used[(from + n) % count]) found = (from + n) % count;
            for (uint32_t n = 0; n < count && found == count; ++n) if (~used[(from + n) % count]) found = (from + n) % count;
            if (found == count) return 0;
            cursor = found * 64 + static_cast<uint32_t>(__builtin_ctzll(~used[found]));
        }
        const uint32_t first = cursor;
        do {
            set(used, cursor++);
            --freeBlocks;
            ++got;
        } while (got < want && cursor % 64 && !bit(used, cursor));
        return first;
    }

    // ---- Requests ----

    // Room for `count` more pages, both here and on the drive. Commits if that can make some. Returns with lock held.
    bool admit(uint32_t count) {
        IOLockLock(lock);
        const bool slow = cached >= slowAt;
        IOLockUnlock(lock);
        if (slow) commit(slowAt);   // if it fails there is still room up to cacheLimit
        for (unsigned attempt = 0;; ++attempt) {
            IOLockLock(lock);
            const bool memory = cached + count <= cacheLimit;
            if (memory && freeBlocks >= uint64_t(cached) + count + spareBlocks) return true;
            if (attempt == 3) {
                if (memory) full = true;
                return false;
            }
            IOLockUnlock(lock);
            commit();
        }
    }

    template<class Seed, class Descriptor>
    uint64_t write(const Seed &disk, Descriptor *buffer, uint64_t offset, uint64_t length, bool &noSpace) {
        uint64_t done = 0;
        while (done < length) {
            // Admit a part at a time: a request can be larger than what fits in memory.
            uint64_t part = length - done;
            if (part > 256 * pageSize) part = 256 * pageSize;
            if (!admit(static_cast<uint32_t>(part / pageSize) + 2)) {
                IOLockUnlock(lock);
                noSpace = true;
                break;
            }
            const uint64_t end = done + part;
            bool ok = true;
            while (done < end && ok) {
                const uint64_t position = offset + done;
                const uint32_t index = static_cast<uint32_t>(position / pageSize), skip = position % pageSize;
                Leaf &leaf = leaves[index / leafPages];
                const uint32_t i = index % leafPages;
                uint64_t n = pageSize - skip;
                if (n > end - done) n = end - done;
                if (!ensureMap(leaf)) { noSpace = true; ok = false; break; }
                uint8_t *page = leaf.fresh ? leaf.fresh->page[i] : nullptr;
                if (!page) {
                    page = static_cast<uint8_t *>(pool.allocate());
                    if (page && !leaf.fresh) leaf.fresh = static_cast<Pages *>(IOMallocZero(sizeof(Pages)));
                    if (!page || !leaf.fresh) {
                        if (page) pool.release(page);
                        noSpace = true;
                        ok = false;
                        break;
                    }
                    if (n != pageSize && !readPage(disk, leaf, index, page)) {
                        pool.release(page);
                        if (!leaf.freshCount) {
                            IOFree(leaf.fresh, sizeof(Pages));
                            leaf.fresh = nullptr;
                        }
                        ok = false;
                        break;
                    }
                    leaf.fresh->page[i] = page;
                    ++leaf.freshCount;
                    ++cached;
                    leaf.dirty = true;
                    if (!oldest) oldest = yogaStoreNow();
                }
                const uint64_t got = buffer->readBytes(done, page + skip, n);
                if (got != n) {     // a page cut short is not written
                    drop(leaf.fresh, leaf.freshCount, i);
                    ok = false;
                    break;
                }
                done += got;
                if (!YogaDataOverlay::blank(page)) continue;
                // Zeros need no space, and on a page that was never anything else not even a note.
                if (leaf.map[i] == onSeed && !(leaf.going && leaf.going->page[i]) && !disk.find(index))
                    drop(leaf.fresh, leaf.freshCount, i);
                else forget(leaf, i);
            }
            IOLockUnlock(lock);
            if (!ok) break;
        }
        return done;
    }

    template<class Seed> bool readPage(const Seed &disk, const Leaf &leaf, uint32_t index, uint8_t *to) {
        const uint32_t i = index % leafPages, block = leaf.map ? leaf.map[i] : onSeed;
        const uint8_t *from = inMemory(leaf, i);
        if (!from && block == onSeed) from = disk.find(index);
        if (from) memcpy(to, from, pageSize);
        else if (block < firstBlock) memset(to, 0, pageSize);
        else {
            if (!yogaStoreIO(false, block, readStage, 1)) {
                ++readFailures;
                return false;
            }
            memcpy(to, readStage, pageSize);
        }
        return true;
    }

    template<class Seed, class Descriptor>
    uint64_t read(const Seed &disk, Descriptor *buffer, uint64_t offset, uint64_t length) {
        static const uint8_t zero[pageSize] = {};
        uint64_t done = 0;
        IOLockLock(lock);
        while (done < length) {
            const uint64_t position = offset + done;
            const uint32_t index = static_cast<uint32_t>(position / pageSize), skip = position % pageSize;
            const Leaf &leaf = leaves[index / leafPages];
            const uint32_t i = index % leafPages, block = leaf.map ? leaf.map[i] : onSeed;
            uint64_t n = pageSize - skip;
            const uint8_t *from = inMemory(leaf, i);
            if (!from && block == onSeed) from = disk.find(index);
            if (!from && block >= firstBlock) {
                uint32_t count = 1;
                while (count < batch && i + count < leafPages && count * pageSize < skip + length - done &&
                       leaf.map[i + count] == block + count && !inMemory(leaf, i + count)) ++count;
                if (!yogaStoreIO(false, block, readStage, count)) {
                    ++readFailures;
                    break;
                }
                from = readStage;
                n = count * pageSize - skip;
            }
            if (n > length - done) n = length - done;
            const uint64_t got = buffer->writeBytes(done, (from ? from : zero) + skip, n);
            if (got > n) break;
            done += got;
            if (got != n) break;
        }
        IOLockUnlock(lock);
        return done;
    }

    template<class Seed, class Descriptor>
    uint64_t transfer(const Seed &disk, Descriptor *buffer, bool writing, uint64_t offset, uint64_t length, bool &noSpace) {
        if (state != State::Ready || offset >= disk.bytes || length > disk.bytes - offset) return 0;
        return writing ? write(disk, buffer, offset, length, noSpace) : read(disk, buffer, offset, length);
    }

    // The file system no longer needs these bytes. Only whole pages go.
    void discard(uint64_t offset, uint64_t length) {
        const uint64_t bytes = uint64_t(pages) * pageSize;
        if (state != State::Ready || offset >= bytes || length > bytes - offset) return;
        uint32_t index = static_cast<uint32_t>((offset + pageSize - 1) / pageSize);
        const uint32_t end = static_cast<uint32_t>((offset + length) / pageSize);
        IOLockLock(lock);
        while (index < end) {
            Leaf &leaf = leaves[index / leafPages];
            uint32_t stop = (index / leafPages + 1) * leafPages;
            if (stop > end) stop = end;
            // Pages only the seed has cost nothing.
            if (leaf.map) for (; index < stop; ++index)
                if (leaf.map[index % leafPages] != onSeed || inMemory(leaf, index % leafPages)) forget(leaf, index % leafPages);
            index = stop;
        }
        IOLockUnlock(lock);
    }

    // ---- Commit ----

    bool due(uint64_t now) const {
        return state == State::Ready && oldest && (cached >= commitPages || now - oldest >= commitAfter);
    }

    // Everything written before this call is on the drive when it returns true. With `least`, only if that many pages
    // still wait once the running commit is done.
    bool commit(uint32_t least = 0) {
        if (state != State::Ready) return false;
        IOLockLock(committing);
        const uint64_t began = yogaStoreNow();
        connection = yogaStoreRestarts();
        IOLockLock(lock);
        const bool nothing = !oldest || cached < least;
        if (!nothing) {
            oldest = 0;
            for (uint32_t w = 0; w < words(); ++w) {
                left[w] |= leaving[w];
                leaving[w] = 0;
            }
            for (uint32_t l = 0; l < leafCount; ++l) {
                leaves[l].going = leaves[l].fresh;
                leaves[l].goingCount = leaves[l].freshCount;
                leaves[l].fresh = nullptr;
                leaves[l].freshCount = 0;
            }
        }
        IOLockUnlock(lock);
        if (nothing) {
            IOLockUnlock(committing);
            return true;
        }
        const bool ok = writePages() && writeMaps() && writeSuper();
        IOLockLock(lock);
        for (uint32_t l = 0; l < leafCount; ++l) finish(leaves[l], ok);
        if (ok) {
            for (uint32_t w = 0; w < words(); ++w) {
                freeBlocks += static_cast<uint32_t>(__builtin_popcountll(left[w]));
                used[w] &= ~left[w];
                left[w] = 0;
            }
            const uint64_t spent = yogaStoreNow() - began;
            ++commits;
            commitTime += spent;
            if (spent > longestCommit) longestCommit = spent;
        } else {
            ++failures;
            if (!oldest) oldest = yogaStoreNow();
        }
        IOLockUnlock(lock);
        IOLockUnlock(committing);
        return ok;
    }

    // The pages the commit wrote leave memory. If it failed they are new again, unless there is a newer one.
    void finish(Leaf &leaf, bool ok) {
        for (uint32_t i = 0; leaf.going && i < leafPages; ++i) {
            if (!leaf.going->page[i]) continue;
            if (ok || (leaf.fresh && leaf.fresh->page[i])) {
                drop(leaf.going, leaf.goingCount, i);
                continue;
            }
            if (!leaf.fresh) {      // take the list as it is
                leaf.fresh = leaf.going;
                leaf.freshCount = leaf.goingCount;
                leaf.going = nullptr;
                leaf.goingCount = 0;
                break;
            }
            leaf.fresh->page[i] = leaf.going->page[i];
            ++leaf.freshCount;
            leaf.going->page[i] = nullptr;
            if (!--leaf.goingCount) {
                IOFree(leaf.going, sizeof(Pages));
                leaf.going = nullptr;
            }
        }
        if (!ok && (leaf.sent || leaf.fresh)) leaf.dirty = true;
        leaf.sent = false;
    }

    // Only the commit uses stage and the refs. lock guards the pages, the maps and the free blocks.
    bool writePages() {
        uint32_t l = 0, i = 0;
        for (;;) {
            IOLockLock(lock);
            uint32_t got = 0, filled = 0, first = 0;
            while (l < leafCount) {
                Leaf &leaf = leaves[l];
                while (leaf.going && i < leafPages && !leaf.going->page[i]) ++i;
                if (!leaf.going || i == leafPages) {
                    ++l;
                    i = 0;
                    continue;
                }
                if (!got && !(first = take(batch, got))) break;
                memcpy(stage + filled * pageSize, leaf.going->page[i], pageSize);
                leave(left, leaf.map[i]);
                leaf.map[i] = first + filled;
                leaf.dirty = true;      // again: the commit before may have written this map after the page came
                ++i;
                if (++filled == got) break;
            }
            for (uint32_t extra = filled; extra < got; ++extra) set(left, first + extra);     // never written
            IOLockUnlock(lock);
            if (!filled) return l == leafCount;
            if (!yogaStoreIO(true, first, stage, filled)) return false;
            pagesWritten += filled;
        }
    }

    bool writeMaps() {
        for (uint32_t l = 0; l < leafCount;) {
            IOLockLock(lock);
            uint32_t got = 0, filled = 0, first = 0;
            bool full = false;
            for (; l < leafCount; ++l) {
                Leaf &leaf = leaves[l];
                if (!leaf.dirty) continue;
                if (!got && !(first = take(batch, got))) { full = true; break; }
                uint8_t *to = stage + filled * pageSize;
                memcpy(to, leaf.map, pageSize);
                leave(left, leaf.ref.block);
                leaf.ref = {first + filled, crc32(to, pageSize)};
                leaf.dirty = false;
                leaf.sent = true;
                if (++filled == got) { ++l; break; }
            }
            for (uint32_t extra = filled; extra < got; ++extra) set(left, first + extra);
            IOLockUnlock(lock);
            if (filled && !yogaStoreIO(true, first, stage, filled)) return false;
            if (full) return false;
            mapsWritten += filled;
        }
        for (uint32_t r = 0; r < rootCount; ++r) {
            Ref *refs = reinterpret_cast<Ref *>(stage);
            bool changed = false;
            memset(stage, 0, pageSize);
            for (uint32_t i = 0; i < rootLeaves && r * rootLeaves + i < leafCount; ++i) {
                changed |= leaves[r * rootLeaves + i].sent;
                refs[i] = leaves[r * rootLeaves + i].ref;
            }
            if (!changed) continue;
            uint32_t got = 0;
            IOLockLock(lock);
            const uint32_t block = take(1, got);
            if (block) leave(left, roots[r].block);
            IOLockUnlock(lock);
            if (!block) return false;
            roots[r] = {block, crc32(stage, pageSize)};
            if (!yogaStoreIO(true, block, stage, 1)) return false;
            ++mapsWritten;
        }
        return true;
    }

    // The generation counts only commits that worked, so a retry goes to the same superblock and the last good one stays.
    bool writeSuper() {
        if (!yogaStoreSync() || !connected()) return false;
        memset(stage, 0, pageSize);
        Super &super = *reinterpret_cast<Super *>(stage);
        memcpy(super.magic, "YOGASUP1", 8);
        super.generation = generation + 1;
        super.pages = pages;
        super.blocks = blocks;
        memcpy(super.seed, seedHash, sizeof(super.seed));
        super.roots = rootCount;
        memcpy(super.root, roots, rootCount * sizeof(Ref));
        super.crc = crc32(&super, offsetof(Super, crc));
        if (!yogaStoreIO(true, 1 + super.generation % 2, stage, 1) || !yogaStoreSync() || !connected()) return false;
        ++generation;
        return true;
    }

    bool connected() {
        if (yogaStoreRestarts() == connection) return true;
        ++torn;
        return false;
    }
};
