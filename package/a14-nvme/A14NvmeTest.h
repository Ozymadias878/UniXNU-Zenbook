// SPDX-License-Identifier: GPL-2.0-only
// Emulator check, off unless a14-nvme=2. Part of A14Nvme.cpp. tests/emulator/nvme-image.py makes the drive: a GPT disk whose Windows
// partition has in every 512 bytes a mark and the number of that place. This reads it in pieces of many sizes, many at a time, also after
// the controller went off by itself, then tries to write by every way macOS has. Afterwards the image on the host must be the same to the byte.
#pragma once

constexpr uint32_t kTestReads = 600, kTestAtOnce = 24, kTestMost = 1u << 20;
constexpr uint64_t kTestMark = 0x454d564e34314120ull;
volatile uint32_t testLanded, testBad;

struct TestRead { IOBufferMemoryDescriptor *buffer; uint64_t block; uint32_t bytes; volatile uint32_t done; };

void testDone(void *target, void *, IOReturn status, UInt64 actual)
{
    auto *t = static_cast<TestRead *>(target);
    uint32_t bad = status != kIOReturnSuccess || actual != t->bytes;
    const auto *words = static_cast<const uint64_t *>(t->buffer->getBytesNoCopy());
    const uint64_t first = t->block * (drive.shown.blockBytes / 512);
    for (uint32_t i = 0; !bad && i < t->bytes / 512; ++i) bad = words[64 * i] != kTestMark || words[64 * i + 1] != first + i || words[64 * i + 63] != ~(first + i);
    if (bad) IOLog("A14 NVMe test: block=%llu bytes=%u status=%x actual=%llu WRONG\n", t->block, t->bytes, status, actual);
    __atomic_fetch_add(&testBad, bad, __ATOMIC_RELAXED);
    __atomic_fetch_add(&testLanded, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&t->done, 1u, __ATOMIC_RELEASE);
}

// Reads `count` pieces of the marked partition. True when all came, and right.
A14_RARE bool testReads(TestRead *reads, uint32_t count)
{
    const uint32_t size = drive.shown.blockBytes;
    const uint64_t from = drive.shown.blocks / 4, span = drive.shown.blocks / 2;
    static uint32_t random = 12345;
    uint32_t refused = 0;
    uint64_t bytes = 0;
    const uint64_t began = nowMs();
    testLanded = 0;
    testBad = 0;
    for (uint32_t n = 0; n < count; ++n) {
        TestRead &t = reads[n % kTestAtOnce];
        while (n >= kTestAtOnce && !__atomic_load_n(&t.done, __ATOMIC_ACQUIRE)) IOSleep(1);
        random = random * 1103515245 + 12345;
        const uint32_t blocks = 1 + (random >> 8) % ((n % 3 ? 131072 : kTestMost) / size);
        t.block = from + (random >> 4) % (span - blocks);
        t.bytes = blocks * size;
        t.done = 0;
        t.buffer->setLength(t.bytes);
        bzero(t.buffer->getBytesNoCopy(), t.bytes);
        IOStorageCompletion completion = {};
        completion.target = &t;
        completion.action = testDone;
        if (drive.disk->doAsyncReadWrite(t.buffer, t.block, blocks, nullptr, &completion) != kIOReturnSuccess) { ++refused; t.done = 1; }
        bytes += t.bytes;
    }
    for (uint32_t i = 0; i < 20000 && testLanded + refused < count; ++i) IOSleep(1);
    IOLog("A14 NVMe test: reads=%u of %u bad=%u refused=%u, %llu MB in %llu ms, interrupts=%u polling=%u repairs=%u\n", testLanded, count, testBad,
          refused, bytes >> 20, nowMs() - began, drive.interrupts, unsigned(drive.polling), drive.repairs);
    return testLanded == count && !testBad && !refused;
}

A14_RARE void nvmeTest(void *, wait_result_t)
{
    IOSleep(5000);
    IOMedia *whole = nullptr;
    const uint32_t media = tellMedia(&whole);
    const uint32_t size = drive.shown.blockBytes;
    const uint64_t from = drive.shown.blocks / 4;
    auto *reads = static_cast<TestRead *>(IOMallocZeroData(sizeof(TestRead) * kTestAtOnce));
    for (uint32_t i = 0; i < kTestAtOnce; ++i) reads[i].buffer = IOBufferMemoryDescriptor::withCapacity(kTestMost, kIODirectionIn);
    bool good = testReads(reads, kTestReads) && !drive.polling && !drive.repairs;
    // The controller goes off behind the driver's back. The reads that then get no answer have to come all the same.
    IOLockLock(drive.lock);
    drive.bus.write(a14::kNvmeControl, 0);
    IOLockUnlock(drive.lock);
    good = testReads(reads, 60) && drive.repairs == 1 && good;
    // The drive goes off when nobody reads for 15 s, and comes back for the next reads.
    const uint32_t rests = drive.rests;
    IOSleep(27000);
    const bool rested = drive.resting && drive.rests == rests + 1;
    good = testReads(reads, 60) && rested && !drive.resting && drive.rises == drive.rests && good;
    IOLog("A14 NVMe test: off=%u, on again times=%u\n", unsigned(rested), drive.rises);

    // Now everything that would change the drive.
    auto *data = IOBufferMemoryDescriptor::withCapacity(4096, kIODirectionOut);
    memset(data->getBytesNoCopy(), 0xaa, 4096);
    IOStorageCompletion completion = {};
    completion.target = &reads[0];
    completion.action = testDone;
    IOBlockStorageDeviceExtent extent = {from, 8};
    const IOReturn direct = drive.disk->doAsyncReadWrite(data, from, 4096 / size, nullptr, &completion);
    const IOReturn unmap = drive.disk->doUnmap(&extent, 1, 0), format = drive.disk->doFormatMedia(drive.shown.blocks * size);
    IOReturn asked = kIOReturnError;
    bool opened = false;
    if (whole) {
        opened = whole->open(drive.disk, 0, IOStorageAccess(kIOStorageAccessReaderWriter));
        UInt64 done = 0;
        asked = whole->write(drive.disk, from * size, data, nullptr, &done);
        if (opened) whole->close(drive.disk);
    }
    IOLog("A14 NVMe test: write=%x unmap=%x format=%x open for writing=%u write through macOS=%x\n", direct, unmap, format, unsigned(opened), asked);
    const bool pass = media == 4 && good && !drive.failures && direct == kIOReturnNotWritable &&
                      unmap == kIOReturnUnsupported && format == kIOReturnUnsupported && !opened && asked != kIOReturnSuccess;
    a14_nvme_farewell();
    IOLog("A14 NVMe test: %s\n", pass ? "PASS" : "FAIL");
    thread_terminate(current_thread());
}
