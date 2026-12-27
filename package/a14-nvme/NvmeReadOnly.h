// SPDX-License-Identifier: GPL-2.0-only
// An NVMe drive that can only be read. The laptop's drive holds its owner's Windows, so "read-only" is not a setting here: there is no
// code that makes a write, erase, format, firmware or settings command. Two things keep it that way.
//  - A command is built in one place each: readCommand() for the queue with the drive's data, and the four set-up steps in start().
//  - Every command passes send(), which puts it in the queue only if nvmeMayGo() knows it. That is a list of what may go, and nothing
//    else in this file writes to a queue.
// The registers have such a list too (nvmeMayWrite). Follows the NVM Express base specification 1.4 and Linux's drivers/nvme/host/pci.c.
// Without IOKit, for tests/a14-nvme.cpp. Bus: read(reg), write(reg, value), sleep(ms), and barrier(), which orders memory and registers.
#pragma once
#include <stdint.h>
#include <string.h>

namespace a14 {

struct NvmeCommand { uint32_t d[16]; };
struct NvmeAnswer { uint32_t result, reserved; uint16_t head, queue, id, status; };
static_assert(sizeof(NvmeCommand) == 64 && sizeof(NvmeAnswer) == 16);

constexpr uint32_t kNvmeRead = 0x02;                                                    // on the data queue
constexpr uint32_t kNvmeCreateSq = 0x01, kNvmeCreateCq = 0x05, kNvmeIdentify = 0x06;    // on the admin queue

// The same number means different things on the two queues: 1 makes a queue on the admin queue and would be a write on the data queue.
// The other bits of the first half (fused commands, scatter lists) stay clear.
constexpr bool nvmeMayGo(bool admin, uint32_t first)
{
    const uint32_t what = first & 0xffff;
    return admin ? what == kNvmeIdentify || what == kNvmeCreateCq || what == kNvmeCreateSq : what == kNvmeRead;
}

constexpr uint32_t kNvmeCap = 0x00, kNvmeVersion = 0x08, kNvmeControl = 0x14, kNvmeStatus = 0x1c,
                   kNvmeQueueSizes = 0x24, kNvmeAdminSq = 0x28, kNvmeAdminCq = 0x30, kNvmeDoorbells = 0x1000;

// Left out on purpose: the reset of the whole subsystem (0x20), the boot partitions (0x40) and the controller's memory (0x50).
constexpr bool nvmeMayWrite(uint32_t reg, uint32_t stride)
{
    return reg == kNvmeControl || (reg >= kNvmeQueueSizes && reg < kNvmeAdminCq + 8) ||
           (reg >= kNvmeDoorbells && reg < kNvmeDoorbells + 4 * stride && !((reg - kNvmeDoorbells) % stride));
}

struct NvmePage { uint8_t *memory; uint64_t address; };     // 4096 bytes

enum NvmeStep { kNvmeReady, kNvmeGone, kNvmeUnfit, kNvmeStaysOn, kNvmeStaysOff, kNvmeSilent, kNvmeRefused, kNvmeNoDisk, kNvmeOddDisk };

struct NvmeDisk {
    uint64_t blocks;
    uint32_t blockBytes, version, transferBytes;
    bool locked;            // the drive itself takes no writes
    char model[41];
};

template<class Bus>
class NvmeReadOnly {
public:
    static constexpr uint32_t kSlots = 16, kSlotPages = 32, kSlotBytes = kSlotPages * 4096;
    enum { kAdminSqPage, kAdminCqPage, kSqPage, kCqPage, kIdentifyPage, kListPage, kPages };

private:
    static constexpr uint32_t kAdminDepth = 16, kDepth = 64;
    struct Queue {
        NvmeCommand *commands;
        volatile NvmeAnswer *answers;
        uint32_t depth, tail, head, phase;
    };
    Bus &bus;
    Queue admin = {}, data = {};
    NvmePage pages[kPages] = {};
    uint64_t slotPages[kSlots][kSlotPages] = {};
    uint16_t ids[kSlots] = {};          // of the command a slot waits for, 0 for none
    uint16_t round = 0;
    uint32_t stride = 4, refusal = 0;
    unsigned readyMs = 0;

    void put(uint32_t reg, uint32_t value) { if (nvmeMayWrite(reg, stride)) bus.write(reg, value); }
    void put64(uint32_t reg, uint64_t value) { put(reg, uint32_t(value)); put(reg + 4, uint32_t(value >> 32)); }

    // The only way into a queue.
    bool send(Queue &queue, const NvmeCommand &command)
    {
        const bool isAdmin = &queue == &admin;
        if (!nvmeMayGo(isAdmin, command.d[0]) || !queue.commands) return false;
        queue.commands[queue.tail] = command;
        queue.tail = (queue.tail + 1) % queue.depth;
        bus.barrier();
        put(kNvmeDoorbells + (isAdmin ? 0 : 2) * stride, queue.tail);
        return true;
    }
    bool take(Queue &queue, NvmeAnswer &answer)
    {
        const volatile NvmeAnswer &next = queue.answers[queue.head];
        answer.status = next.status;
        if ((answer.status & 1) != queue.phase) return false;
        bus.barrier();
        answer.result = next.result;
        answer.id = next.id;
        if (++queue.head == queue.depth) { queue.head = 0; queue.phase ^= 1; }
        return true;
    }
    void taken(Queue &queue) { put(kNvmeDoorbells + (&queue == &admin ? 1 : 3) * stride, queue.head); }

    NvmeStep ask(NvmeCommand &command)
    {
        const uint16_t id = ++round ? round : ++round;
        command.d[0] |= uint32_t(id) << 16;
        if (!send(admin, command)) return kNvmeRefused;
        for (unsigned ms = 0; ms < 5000; ++ms) {
            NvmeAnswer answer;
            if (take(admin, answer)) {
                taken(admin);
                if (answer.id != id) continue;
                refusal = answer.status >> 1;
                return refusal ? kNvmeRefused : kNvmeReady;
            }
            if (bus.read(kNvmeStatus) == ~0u) return kNvmeGone;
            bus.sleep(1);
        }
        return kNvmeSilent;
    }
    NvmeStep identify(uint32_t what, uint32_t space)
    {
        memset(pages[kIdentifyPage].memory, 0, 4096);
        NvmeCommand c = {};
        c.d[0] = kNvmeIdentify;
        c.d[1] = space;
        c.d[6] = uint32_t(pages[kIdentifyPage].address);
        c.d[7] = uint32_t(pages[kIdentifyPage].address >> 32);
        c.d[10] = what;
        return ask(c);
    }
    bool waitReady(bool on)
    {
        for (unsigned ms = 0;; ms += 2) {
            const uint32_t status = bus.read(kNvmeStatus);
            if (status == ~0u) return false;
            if (on && (status & 2)) return false;       // it says that it failed
            if ((status & 1) == unsigned(on)) return true;
            if (ms >= readyMs) return false;
            bus.sleep(2);
        }
    }
    template<class T> T identified(uint32_t at) const { T value; memcpy(&value, pages[kIdentifyPage].memory + at, sizeof value); return value; }

    static void readCommand(NvmeCommand &c, uint64_t block, uint32_t blocks, uint64_t first, uint64_t second)
    {
        c = {};
        c.d[0] = kNvmeRead;
        c.d[1] = 1;                             // the first namespace, which is the whole of a laptop's drive
        c.d[6] = uint32_t(first);
        c.d[7] = uint32_t(first >> 32);
        c.d[8] = uint32_t(second);
        c.d[9] = uint32_t(second >> 32);
        c.d[10] = uint32_t(block);
        c.d[11] = uint32_t(block >> 32);
        c.d[12] = blocks - 1;
    }

public:
    NvmeDisk disk = {};

    explicit NvmeReadOnly(Bus &b) : bus(b) {}
    void page(uint32_t which, const NvmePage &p) { if (which < kPages) pages[which] = p; }
    void slotPage(uint32_t slot, uint32_t index, uint64_t address) { if (slot < kSlots && index < kSlotPages) slotPages[slot][index] = address; }
    uint32_t lastRefusal() const { return refusal; }    // status code, with its type from bit 8 on
    bool alive() { const uint32_t s = bus.read(kNvmeStatus); return s != ~0u && (s & 3) == 1; }

    // From a controller in any state to one that takes reads. May be called again after a failure.
    NvmeStep start()
    {
        const uint32_t cap = bus.read(kNvmeCap), capHigh = bus.read(kNvmeCap + 4);
        if (cap == ~0u) return kNvmeGone;
        stride = 4u << (capHigh & 15);
        readyMs = ((cap >> 24) + 1) * 500;
        disk = {};
        disk.version = bus.read(kNvmeVersion);
        // Pages of 4096 bytes and the ordinary command set.
        if ((capHigh >> 16 & 15) || !(capHigh >> 5 & 1) || (capHigh & 15) > 8 || (cap & 0xffff) < 1) return kNvmeUnfit;
        if (!off()) return kNvmeStaysOn;

        for (uint32_t i = 0; i < kPages; ++i) memset(pages[i].memory, 0, 4096);
        for (uint16_t &id : ids) id = 0;
        const uint32_t most = (cap & 0xffff) + 1;
        admin = {reinterpret_cast<NvmeCommand *>(pages[kAdminSqPage].memory), reinterpret_cast<NvmeAnswer *>(pages[kAdminCqPage].memory), kAdminDepth, 0, 0, 1};
        data = {reinterpret_cast<NvmeCommand *>(pages[kSqPage].memory), reinterpret_cast<NvmeAnswer *>(pages[kCqPage].memory), most < kDepth ? most : kDepth, 0, 0, 1};
        if (data.depth <= kSlots) return kNvmeUnfit;
        bus.barrier();
        put(kNvmeQueueSizes, (kAdminDepth - 1) << 16 | (kAdminDepth - 1));
        put64(kNvmeAdminSq, pages[kAdminSqPage].address);
        put64(kNvmeAdminCq, pages[kAdminCqPage].address);
        put(kNvmeControl, 4u << 20 | 6u << 16 | 1);     // entries of 16 and 64 bytes, on
        if (!waitReady(true)) return kNvmeStaysOff;

        NvmeStep step = identify(1, 0);                 // the controller
        if (step) return step;
        memcpy(disk.model, pages[kIdentifyPage].memory + 24, 40);
        for (int i = 39; i >= 0 && (disk.model[i] == ' ' || !disk.model[i]); --i) disk.model[i] = 0;
        for (char &c : disk.model) if (c && (c < ' ' || c > '~')) c = '?';
        const uint32_t limit = identified<uint8_t>(77);
        disk.transferBytes = limit && limit < 5 ? 4096u << limit : kSlotBytes;

        if ((step = identify(0, 1))) return step;       // the first namespace
        const uint64_t blocks = identified<uint64_t>(0);
        const uint32_t format = identified<uint32_t>(128 + 4 * (identified<uint8_t>(26) & 15)), shift = format >> 16 & 0xff;
        disk.locked = identified<uint8_t>(99) & 1;
        if (!blocks) return kNvmeNoDisk;
        // Blocks of 512 or 4096 bytes without extra bytes, which have no place here.
        if ((shift != 9 && shift != 12) || (format & 0xffff) || (identified<uint8_t>(29) & 7) || blocks > ~0ull >> shift) return kNvmeOddDisk;
        disk.blockBytes = 1u << shift;

        NvmeCommand c = {};
        c.d[0] = kNvmeCreateCq;
        c.d[6] = uint32_t(pages[kCqPage].address);
        c.d[7] = uint32_t(pages[kCqPage].address >> 32);
        c.d[10] = (data.depth - 1) << 16 | 1;
        c.d[11] = 3;                                    // interrupt vector 0, on; memory in one piece
        if ((step = ask(c))) return step;
        c = {};
        c.d[0] = kNvmeCreateSq;
        c.d[6] = uint32_t(pages[kSqPage].address);
        c.d[7] = uint32_t(pages[kSqPage].address >> 32);
        c.d[10] = (data.depth - 1) << 16 | 1;
        c.d[11] = 1u << 16 | 1;                         // answers go to queue 1; memory in one piece
        if ((step = ask(c))) return step;
        disk.blocks = blocks;
        return kNvmeReady;
    }

    // Turns the controller off, which ends every command it has. After true it touches no memory any more.
    bool off()
    {
        const uint32_t control = bus.read(kNvmeControl);
        if (control == ~0u) return false;
        put(kNvmeControl, control & ~(3u << 14 | 1u));
        return waitReady(false);
    }

    // Before the power goes: lets the drive finish its own housekeeping, as any system does at shutdown.
    bool farewell()
    {
        const uint32_t control = bus.read(kNvmeControl);
        if (control == ~0u || !(control & 1)) return false;
        put(kNvmeControl, (control & ~(3u << 14)) | 1u << 14);
        for (unsigned ms = 0; ms < 3000; ms += 5) {
            const uint32_t status = bus.read(kNvmeStatus);
            if (status == ~0u) return false;
            if ((status >> 2 & 3) == 2) return true;
            bus.sleep(5);
        }
        return false;
    }

    // Reads into the slot's pages. The caller gives a free slot and at most disk.transferBytes. False: nothing was sent.
    bool read(uint32_t slot, uint64_t block, uint32_t blocks)
    {
        if (!disk.blocks || slot >= kSlots || ids[slot] || !blocks || block >= disk.blocks || blocks > disk.blocks - block ||
            blocks > disk.transferBytes / disk.blockBytes) return false;
        const uint32_t used = (blocks * disk.blockBytes + 4095) / 4096;
        uint64_t second = used > 1 ? slotPages[slot][1] : 0;
        if (used > 2) {
            const uint32_t at = slot * 256;             // a list of its own for each slot: up to 31 pages after the first
            memcpy(pages[kListPage].memory + at, &slotPages[slot][1], 8 * (used - 1));
            second = pages[kListPage].address + at;
        }
        round = (round + 1) & 0xfff;
        const uint16_t id = uint16_t((round ? round : ++round) << 4 | slot);
        NvmeCommand c;
        readCommand(c, block, blocks, slotPages[slot][0], second);
        c.d[0] |= uint32_t(id) << 16;
        ids[slot] = id;
        if (send(data, c)) return true;
        ids[slot] = 0;
        return false;
    }

    // Hands every answer that has come to done(slot, status), 0 for success. An answer nobody waits for is dropped.
    template<class Done> unsigned reap(Done done)
    {
        NvmeAnswer answer;
        unsigned count = 0;
        if (!data.answers) return 0;
        while (take(data, answer)) {
            ++count;
            const uint32_t slot = answer.id & 15;
            if (!answer.id || ids[slot] != answer.id) continue;
            ids[slot] = 0;
            done(slot, uint32_t(answer.status >> 1));
        }
        if (count) taken(data);
        return count;
    }
    // After off(): the slot's command will not be answered any more.
    void forget(uint32_t slot) { if (slot < kSlots) ids[slot] = 0; }
};

}  // namespace a14
