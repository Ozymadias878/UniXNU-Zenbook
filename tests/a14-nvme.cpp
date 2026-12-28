// SPDX-License-Identifier: GPL-2.0-only
// The internal drive's driver on a model of the drive and of its PCIe link. First that no way through the driver can send anything but the
// read and the four set-up commands, then that reads are right, then what happens when the drive fails.
// g++ -std=c++20 -Wall -Wextra -O1 -fsanitize=address,undefined -I package/a14-nvme tests/a14-nvme.cpp -o /tmp/a14-nvme && /tmp/a14-nvme
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#define private public      // the test goes at the innermost function, too
#include "NvmeReadOnly.h"
#undef private
#include "A14NvmeLink.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
using namespace a14;

// ---- the drive ----
struct Drive {
    uint32_t stride = 4, blockBytes = 512, mdts = 5, metadata = 0, locked = 0;
    uint64_t blocks = 1u << 20;
    uint32_t cc = 0, csts = 0, aqa = 0, mqes = 1023;
    uint64_t asq = 0, acq = 0, sq = 0, cq = 0;
    uint32_t depth[2] = {}, sqHead[2] = {}, cqTail[2] = {}, phase[2] = {1, 1};
    bool dead = false, neverReady = false, neverOff = false, silent = false, failed = false;
    unsigned failReads = 0, staleAnswers = 0;
    std::string wrong;
    std::map<std::pair<bool, uint32_t>, unsigned> commands;
    std::set<uint32_t> writes;
    unsigned doorbells = 0;

    static uint8_t content(uint64_t at) { return uint8_t(at * 2654435761u >> 13 ^ at >> 9); }
    uint32_t read(uint32_t reg)
    {
        if (dead) return ~0u;
        switch (reg) {
        case 0x00: return mqes | 1u << 16 | 1u << 24;
        case 0x04: return uint32_t(__builtin_ctz(stride / 4)) | 1u << 5;
        case 0x08: return 0x10400;
        case 0x14: return cc;
        case 0x1c: return csts | (failed ? 2 : 0);
        }
        wrong = "read of an odd register";
        return 0;
    }
    void write(uint32_t reg, uint32_t value)
    {
        writes.insert(reg);
        if (dead) return;
        auto half = [&](uint64_t &r, bool high) { r = high ? (r & 0xffffffff) | uint64_t(value) << 32 : (r & ~0xffffffffull) | value; };
        if (reg == 0x14) {
            cc = value;
            if (value >> 14 & 3) csts = (csts & 1) | 2u << 2;
            else if (value & 1) {
                if (!neverReady) csts = 1;
                depth[0] = (aqa & 0xfff) + 1;
                sq = cq = depth[1] = 0;
                for (int i : {0, 1}) { sqHead[i] = cqTail[i] = 0; phase[i] = 1; }
            } else if (!neverOff) csts = 0;
        } else if (reg == 0x24) aqa = value;
        else if (reg == 0x28 || reg == 0x2c) half(asq, reg & 4);
        else if (reg == 0x30 || reg == 0x34) half(acq, reg & 4);
        else if (reg == 0x1000) ring(0, value);
        else if (reg == 0x1000 + 2 * stride) ring(1, value);
        else if (reg == 0x1000 + stride || reg == 0x1000 + 3 * stride) {}
        else wrong = "write of an odd register";
    }
    void sleep(unsigned) {}
    void barrier() {}
    void ring(int queue, uint32_t tail)
    {
        ++doorbells;
        if (!(csts & 1) || tail >= depth[queue] || (queue && !sq)) { wrong = "doorbell of a queue that is not there"; return; }
        while (sqHead[queue] != tail) {
            const NvmeCommand c = reinterpret_cast<NvmeCommand *>(queue ? sq : asq)[sqHead[queue]];
            sqHead[queue] = (sqHead[queue] + 1) % depth[queue];
            const uint32_t status = queue ? data(c) : admin(c);
            if (silent) continue;
            if (staleAnswers) { --staleAnswers; post(queue, uint16_t((c.d[0] >> 16) ^ 0x7770), 0); }
            post(queue, uint16_t(c.d[0] >> 16), status);
        }
    }
    void post(int queue, uint16_t id, uint32_t status)
    {
        NvmeAnswer &a = reinterpret_cast<NvmeAnswer *>(queue ? cq : acq)[cqTail[queue]];
        a = {0, 0, uint16_t(sqHead[queue]), uint16_t(queue), id, uint16_t(status << 1 | phase[queue])};
        if (++cqTail[queue] == depth[queue]) { cqTail[queue] = 0; phase[queue] ^= 1; }
    }
    static uint64_t pair(const NvmeCommand &c, int at) { return c.d[at] | uint64_t(c.d[at + 1]) << 32; }
    uint32_t admin(const NvmeCommand &c)
    {
        const uint32_t op = c.d[0] & 0xffff;
        ++commands[{true, op}];
        auto *out = reinterpret_cast<uint8_t *>(pair(c, 6));
        if (op == 6 && c.d[10] == 1) {
            memset(out, 0, 4096);
            memcpy(out + 4, "SERIALNUMBER12345678", 20);
            memcpy(out + 24, "Model of a drive                        ", 40);
            out[77] = uint8_t(mdts);
        } else if (op == 6 && c.d[10] == 0 && c.d[1] == 1) {
            memset(out, 0, 4096);
            memcpy(out, &blocks, 8);
            out[26] = 1;
            const uint32_t format = metadata | uint32_t(__builtin_ctz(blockBytes)) << 16;
            memcpy(out + 132, &format, 4);
            out[99] = uint8_t(locked);
        } else if (op == 5) {
            if (c.d[10] >> 16 > mqes || (c.d[10] & 0xffff) != 1 || c.d[11] != 3) wrong = "answer queue";
            depth[1] = (c.d[10] >> 16) + 1;
            cq = pair(c, 6);
        } else if (op == 1) {
            if (!cq || (c.d[10] & 0xffff) != 1 || c.d[11] != (1u << 16 | 1)) wrong = "command queue";
            sq = pair(c, 6);
        } else wrong = "admin command";
        return 0;
    }
    uint32_t data(const NvmeCommand &c)
    {
        const uint32_t op = c.d[0] & 0xffff;
        ++commands[{false, op}];
        if (op != 2 || c.d[1] != 1 || c.d[2] || c.d[3] || c.d[4] || c.d[5] || c.d[12] >> 16 || c.d[13] || c.d[14] || c.d[15]) { wrong = "data command"; return 1; }
        const uint64_t block = pair(c, 10);
        const uint32_t count = (c.d[12] & 0xffff) + 1, bytes = count * blockBytes;
        if (block + count > blocks || bytes > (mdts ? 4096u << mdts : ~0u)) { wrong = "range"; return 1; }
        if (failReads) { --failReads; return 0x281; }
        const uint64_t first = pair(c, 6), second = pair(c, 8);
        const uint32_t pages = (bytes + 4095) / 4096;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint64_t page = !i ? first : pages == 2 ? second : reinterpret_cast<const uint64_t *>(second)[i - 1];
            if (!page || page % 4096) { wrong = "page"; return 1; }
            for (uint32_t b = 0; b < 4096 && 4096 * i + b < bytes; ++b) reinterpret_cast<uint8_t *>(page)[b] = content(block * blockBytes + 4096 * i + b);
        }
        return 0;
    }
};

using Nvme = NvmeReadOnly<Drive>;
struct Memory {
    std::vector<uint8_t *> pages;
    ~Memory() { for (uint8_t *p : pages) free(p); }
    explicit Memory(Nvme &n)
    {
        for (uint32_t i = 0; i < Nvme::kPages + Nvme::kSlots * Nvme::kSlotPages; ++i) pages.push_back(static_cast<uint8_t *>(aligned_alloc(4096, 4096)));
        for (uint32_t i = 0; i < Nvme::kPages; ++i) n.page(i, {pages[i], uint64_t(pages[i])});
        for (uint32_t s = 0; s < Nvme::kSlots; ++s)
            for (uint32_t i = 0; i < Nvme::kSlotPages; ++i) n.slotPage(s, i, uint64_t(slot(s, i)));
    }
    uint8_t *slot(uint32_t s, uint32_t i) { return pages[Nvme::kPages + s * Nvme::kSlotPages + i]; }
    bool holds(uint32_t s, uint64_t at, uint32_t bytes)
    {
        for (uint32_t b = 0; b < bytes; ++b) if (slot(s, b / 4096)[b % 4096] != Drive::content(at + b)) return false;
        return true;
    }
};

// Everything a caller could try to send, at the innermost place where commands go.
void onlyReads()
{
    unsigned allowed[2] = {};
    for (uint32_t first = 0; first < 0x10000; ++first) for (bool admin : {false, true}) allowed[admin] += nvmeMayGo(admin, first);
    CHECK(allowed[0] == 1 && allowed[1] == 3);

    Drive d;
    Nvme n(d);
    Memory m(n);
    CHECK(n.start() == kNvmeReady && d.wrong.empty());
    std::vector<uint8_t> before(m.pages[Nvme::kSqPage], m.pages[Nvme::kSqPage] + 4096), beforeAdmin(m.pages[0], m.pages[0] + 4096);
    const unsigned rung = d.doorbells;
    for (uint32_t first = 0; first < 0x10000; ++first) {
        NvmeCommand c;
        for (uint32_t &w : c.d) w = 0x01010101 * (first & 0xff);
        c.d[0] = 0x55550000 | first;
        if (first != 2) CHECK(!n.send(n.data, c));
        if (first != 1 && first != 5 && first != 6) CHECK(!n.send(n.admin, c));
    }
    CHECK(d.doorbells == rung && !memcmp(before.data(), m.pages[Nvme::kSqPage], 4096) && !memcmp(beforeAdmin.data(), m.pages[0], 4096));

    // Registers: control, the admin queue's place and the four doorbells.
    d.writes.clear();
    d.dead = true;      // only takes notes
    for (uint32_t reg = 0; reg < 0x4000; ++reg) n.put(reg, 0);
    CHECK(d.writes == (std::set<uint32_t>{0x14, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                                          0x1000, 0x1004, 0x1008, 0x100c}));
}

void reads(uint32_t blockBytes, uint32_t mdts, uint32_t stride, uint32_t mqes)
{
    Drive d;
    d.blockBytes = blockBytes;
    d.mdts = mdts;
    d.stride = stride;
    d.mqes = mqes;
    Nvme n(d);
    Memory m(n);
    CHECK(n.start() == kNvmeReady && d.wrong.empty());
    CHECK(n.disk.blockBytes == blockBytes && n.disk.blocks == d.blocks && !strcmp(n.disk.model, "Model of a drive") && !n.disk.locked);
    CHECK(n.disk.transferBytes == (mdts && mdts < 5 ? 4096u << mdts : 131072));
    const uint32_t most = n.disk.transferBytes / blockBytes;
    CHECK(!n.read(0, d.blocks, 1) && !n.read(0, d.blocks - 1, 2) && !n.read(0, 0, 0) && !n.read(0, 0, most + 1) && !n.read(16, 0, 1) && !n.read(0, ~0ull, 2));
    uint32_t random = 7;
    unsigned done = 0;
    for (unsigned round = 0; round < 60; ++round) {
        struct { uint64_t block; uint32_t blocks; } asked[Nvme::kSlots];
        for (uint32_t s = 0; s < Nvme::kSlots; ++s) {
            random = random * 1103515245 + 12345;
            asked[s].blocks = round == 0 ? 1 + s % most : round == 1 ? most : 1 + (random >> 9) % most;
            asked[s].block = s == 3 ? d.blocks - asked[s].blocks : (random >> 5) % (d.blocks - most);
            CHECK(n.read(s, asked[s].block, asked[s].blocks));
            CHECK(!n.read(s, 0, 1));    // the slot is taken
        }
        n.reap([&](uint32_t s, uint32_t status) { CHECK(!status && m.holds(s, asked[s].block * blockBytes, asked[s].blocks * blockBytes)); ++done; });
    }
    CHECK(done == 960 && d.wrong.empty());
    CHECK((d.commands == std::map<std::pair<bool, uint32_t>, unsigned>{{{true, 6}, 2}, {{true, 5}, 1}, {{true, 1}, 1}, {{false, 2}, 960}}));
    CHECK(n.farewell() && (d.cc >> 14 & 3) == 1);
}

void troubles()
{
    auto start = [](auto change) { Drive d; change(d); Nvme n(d); Memory m(n); const NvmeStep s = n.start(); CHECK(d.wrong.empty()); return s; };
    CHECK(start([](Drive &d) { d.dead = true; }) == kNvmeGone);
    CHECK(start([](Drive &d) { d.neverReady = true; }) == kNvmeStaysOff);
    CHECK(start([](Drive &d) { d.failed = true; }) == kNvmeStaysOff);
    CHECK(start([](Drive &d) { d.csts = 1; d.cc = 1; d.neverOff = true; }) == kNvmeStaysOn);
    CHECK(start([](Drive &d) { d.csts = 1; d.cc = 0x460001; }) == kNvmeReady);     // the firmware left it on
    CHECK(start([](Drive &d) { d.silent = true; }) == kNvmeSilent);
    CHECK(start([](Drive &d) { d.metadata = 8; }) == kNvmeOddDisk);
    CHECK(start([](Drive &d) { d.blockBytes = 2048; }) == kNvmeOddDisk);
    CHECK(start([](Drive &d) { d.blocks = 0; }) == kNvmeNoDisk);
    CHECK(start([](Drive &d) { d.mqes = 7; }) == kNvmeUnfit);
    CHECK(start([](Drive &d) { d.staleAnswers = 3; }) == kNvmeReady);

    Drive d;
    d.locked = 1;
    Nvme n(d);
    Memory m(n);
    CHECK(n.start() == kNvmeReady && n.disk.locked && n.alive());
    d.failReads = 1;
    unsigned bad = 0, good = 0;
    auto count = [&](uint32_t, uint32_t status) { ++(status ? bad : good); };
    CHECK(n.read(0, 5, 1) && n.read(1, 5, 1));
    n.reap(count);
    CHECK(bad == 1 && good == 1);
    d.staleAnswers = 1;                                     // of a read from before a restart
    CHECK(n.read(2, 9, 1));
    n.reap(count);
    CHECK(bad == 1 && good == 2);
    d.silent = true;                                        // stuck: off, on, and the read again
    CHECK(n.read(3, 77, 8));
    CHECK(!n.reap(count));
    d.silent = false;
    CHECK(n.farewell() && n.off() && n.start() == kNvmeReady);      // rests and comes back
    CHECK(n.off() && n.start() == kNvmeReady && n.read(3, 77, 8) && n.reap(count) == 1 && good == 3 && m.holds(3, 77 * 512, 4096));
    d.dead = true;
    CHECK(!n.alive() && !n.off() && !n.farewell() && d.wrong.empty());
}

// ---- the link ----
struct Laptop {
    std::map<uint32_t, uint32_t> reg;
    std::string wrong;
    bool settings = true, dead = false, present = true, stuckClock = false, noPower = false;
    uint32_t classCode = 0x01080200, msiHead = 0x00800005, barMask = 0xffffc004;
    unsigned resets = 0;

    explicit Laptop(bool running = false)
    {
        reg[kNvmeGcc + 0x31004] = reg[kNvmeGcc + 0x8e000] = running ? 1u << 31 : 1;
        for (uint32_t c : {0x31038, 0x31034, 0x3101c, 0x31018, 0x3105c, 0x31044, 0x10030, 0x10018}) reg[kNvmeGcc + c] = running ? 0 : 1u << 31;
        reg[kNvmeTlmm + 18 * 0x1000] = 1u << 9 | 1u << 11;
        reg[kNvmeTlmm + 18 * 0x1000 + 4] = 3;
        reg[kNvmeTlmm + 152 * 0x1000 + 4] = running ? 2 : 0;
        if (running) reg[kNvmeParf + 0x1b0] = 1u << 8;
    }
    bool ready()
    {
        if (!(reg[kNvmeGcc + 0x31004] & reg[kNvmeGcc + 0x8e000] & 1u << 31)) return false;
        for (uint32_t c : {0x31038, 0x31034, 0x3101c, 0x31018, 0x3105c, 0x31044, 0x10030, 0x10018}) if (reg[kNvmeGcc + c] & 1u << 31) return false;
        return true;
    }
    bool up() { return !dead && ready() && (reg[kNvmeParf + 0x1b0] & 1u << 8) && (reg[kNvmeTlmm + 152 * 0x1000 + 4] & 2) && !(reg[kNvmeGcc + 0x31088] & 3); }
    void touch(uint32_t at)
    {
        const bool gcc = at >= kNvmeGcc && at < kNvmeGcc + 0xb0000, pins = at == kNvmeTlmm + 18 * 0x1000 || at == kNvmeTlmm + 18 * 0x1000 + 4 ||
                   (at >= kNvmeTlmm + 152 * 0x1000 && at < kNvmeTlmm + 155 * 0x1000), tcsr = at == kNvmeTcsr + 0x12c;
        if (at == kNvmeGcc + 0xac01c) wrong = "the reset that erases the PHY's settings";
        if (gcc || pins || tcsr) return;
        if (!ready()) wrong = "a block without power or clocks";
        if (at >= kNvmeConfig && at < kNvmeSpace + kNvmeSpaceBytes && !up()) wrong = "the drive without a link";
        if (at >= kNvmeSpace && (!(reg[kNvmeConfig + 4] & 2) || at < reg[kNvmeConfig + 0x10])) wrong = "the drive's registers before they have a place";
    }
    uint32_t read(uint32_t at)
    {
        touch(at);
        switch (at) {
        case kNvmePhy + 0x1244: case kNvmePhy + 0x1240: return settings ? 3 : 0;
        case kNvmePhy + 0x1214: return 0;
        case kNvmeRoot: return 0x011117cb;
        case kNvmeRoot + 0x728: return up() ? 0x11 : 1;
        case kNvmeRoot + 0x72c: return up() ? 1u << 4 : 0;
        case kNvmeRoot + 0x100: return 0x14810019;
        case kNvmeConfig: return present ? 0x12345678 : ~0u;
        case kNvmeConfig + 8: return classCode;
        case kNvmeConfig + 0x10: return reg[at] == ~0u ? barMask : reg[at];
        case kNvmeConfig + 0x34: return 0x40;
        case kNvmeConfig + 0x40: return 0x00005010;
        case kNvmeConfig + 0x50: return 0x00006011 | (reg[at] & 0xc0000000);
        case kNvmeConfig + 0x54: return 0x2000;
        case kNvmeConfig + 0x60: return msiHead | (reg[at] & 1u << 16);
        }
        return reg[at];
    }
    void write(uint32_t at, uint32_t value)
    {
        touch(at);
        if ((at == kNvmeGcc + 0x31004 || at == kNvmeGcc + 0x8e000) && !(value & 1) && !noPower) value |= 1u << 31;
        if ((at == kNvmeGcc + 0x31004 || at == kNvmeGcc + 0x8e000) && value & 1) value &= ~(1u << 31);
        if (at == kNvmeGcc + 0x52018 && !(value >> 20 & 0x1ff))
            for (uint32_t c : {0x31038, 0x31034, 0x3101c, 0x31018, 0x3105c, 0x31044}) reg[kNvmeGcc + c] = 1u << 31;
        if (at == kNvmeGcc + 0x31000 && (value & 1)) ++resets;
        if (at == kNvmeTlmm + 18 * 0x1000 + 4 && !(value & 2)) wrong = "the drive's supply goes off";
        if (at == kNvmeTlmm + 18 * 0x1000 && !(value & 1u << 9)) wrong = "the drive's supply is let go";
        if (at == kNvmeGcc + 0x52018 && (value >> 20 & 0x1ff) == 0x1ff && !stuckClock)
            for (uint32_t c : {0x31038, 0x31034, 0x3101c, 0x31018, 0x3105c, 0x31044, 0x10030, 0x10018}) reg[kNvmeGcc + c] = 0;
        reg[at] = value;
    }
    bool answers(uint32_t at, uint32_t &value) { value = read(at); return true; }
    void sleep(unsigned) {}
    void delay(unsigned) {}
    void say(const char *) {}
};

void link()
{
    Laptop l;
    NvmeLink<Laptop> k(l);
    CHECK(!k.runs() && l.wrong.empty());            // looks without touching a block that is off
    CHECK(k.start(3) == kLinkReady && l.wrong.empty() && l.resets == 1 && k.up());
    CHECK((l.reg[kNvmeRoot + 0x7c] & 0x3ff) == 0x43 && (l.reg[kNvmeRoot + 0xa0] & 15) == 3 && l.reg[kNvmeRoot + 0x10c] == 0x55555555);
    CHECK(k.open() == kLinkReady && l.wrong.empty());
    CHECK(k.bar == 0x70300000 && k.barBytes == 0x4000 && k.pcieCap == 0x40 && k.msixCap == 0x50 && k.msiCap == 0x60);
    CHECK((l.reg[kNvmeConfig + 4] & 7) == 2);       // its registers answer, but it cannot reach memory yet
    CHECK(k.interrupts(0x8812345ffcull) && l.reg[kNvmeConfig + 0x64] == 0x12345ffc && l.reg[kNvmeConfig + 0x68] == 0x88 && l.reg[kNvmeRoot + 0x824] == 0x88);
    k.enable();
    CHECK((l.reg[kNvmeConfig + 4] & 7) == 6);
    k.disable();
    CHECK(!(l.reg[kNvmeConfig + 4] & 7) && !l.reg[kNvmeMsiEnable] && l.wrong.empty());
    // Off and on again: nothing is touched without its clocks, the supply and the PHY's settings stay, and the way back is the usual start.
    for (unsigned i = 0; i < 3; ++i) {
        k.stop();
        CHECK(l.wrong.empty() && !l.ready() && !k.runs() && !(l.reg[kNvmeTlmm + 152 * 0x1000 + 4] & 2));
        CHECK(!(l.reg[kNvmeGcc + 0x52018] >> 20 & 0x1ff) && l.reg[kNvmeGcc + 0x52000] & 1u << 20 && l.reg[kNvmeGcc + 0x52028] & 1u << 12);
        CHECK(k.start(3) == kLinkReady && k.open() == kLinkReady && k.bar == 0x70300000 && l.wrong.empty());
        k.enable();
        k.disable();
    }
    CHECK(k.start(1) == kLinkReady && k.open() == kLinkReady && (l.reg[kNvmeRoot + 0x7c] & 15) == 1);

    // A drive with the short form of MSI cannot take a high address: MSI-X instead.
    l.msiHead = 0x00000005;
    CHECK(k.open() == kLinkReady && k.interrupts(0x8812345ffcull) && l.reg[k.bar + 0x2000] == 0x12345ffc && l.reg[k.bar + 0x2004] == 0x88 && l.wrong.empty());

    Laptop running(true);
    NvmeLink<Laptop> kept(running);
    CHECK(kept.runs() && kept.open() == kLinkReady && !running.resets && running.wrong.empty());

    auto start = [](auto change) { Laptop x; change(x); NvmeLink<Laptop> t(x); const NvmeLinkStep s = t.start(3), o = s ? s : t.open(); CHECK(x.wrong.empty()); return o; };
    Laptop empty;
    empty.settings = false;
    NvmeLink<Laptop> none(empty);
    CHECK(none.start(3) == kLinkNoSettings && !empty.resets && empty.wrong.empty());
    CHECK(start([](Laptop &x) { x.noPower = true; }) == kLinkNoPower);
    CHECK(start([](Laptop &x) { x.stuckClock = true; }) == kLinkNoClock);
    CHECK(start([](Laptop &x) { x.dead = true; }) == kLinkDown);
    CHECK(start([](Laptop &x) { x.present = false; }) == kLinkNoDrive);
    CHECK(start([](Laptop &x) { x.classCode = 0x02000000; }) == kLinkNotNvme);
    CHECK(start([](Laptop &x) { x.barMask = 0xf0000004; }) == kLinkNoRoom);
}

int main()
{
    onlyReads();
    reads(512, 5, 4, 1023);
    reads(512, 0, 4, 63);
    reads(512, 2, 8, 20);
    reads(4096, 5, 4, 255);
    reads(4096, 1, 16, 1023);
    troubles();
    link();
    puts("a14-nvme: PASS");
}
