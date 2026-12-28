// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-bluetooth/A14BtPause.h. A model of macOS searches all the time and connects a keyboard, a model of the chip loses each new
// link while a search runs. The bytes pass in pieces of every size, and macOS often takes only some. Expected: links live, every command
// has one answer of its own kind, every search ends in its time, macOS gets each packet in one piece, the chip never gets two commands at once from the class, and other bytes stay as they are.
#include "A14BtPause.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

using Bytes = std::vector<uint8_t>;
static constexpr uint64_t kMs = 1000000;
static std::mt19937 rnd(1);
static unsigned upTo(unsigned n) { return rnd() % (n + 1); }

struct World {
    uint64_t now = 1;
    std::deque<uint8_t> toMac, toChip;      // what the two ends have received
    size_t rest = 0;                        // of the packet that macOS did not take whole
    bool noise = false;
    unsigned macRoom = 1u << 20, pauses = 0, plan = 0;
} world;

struct Side {
    size_t mac(const uint8_t *p, size_t n)
    {
        // One piece for each packet. Only a piece that macOS did not take whole goes on in the next one.
        if (world.noise) {}
        else if (!world.rest) {
            CHECK(n >= 3);
            const size_t header = p[0] == 4 ? 3 : p[0] == 2 ? 5 : 4;
            CHECK(n == header + (p[0] == 4 ? p[2] : p[0] == 2 ? p[3] | p[4] << 8 : p[3]));
        } else CHECK(n == world.rest);
        const size_t all = n;
        n = std::min<size_t>(n, world.macRoom);
        world.rest = all - n;
        world.macRoom -= unsigned(n);
        world.toMac.insert(world.toMac.end(), p, p + n);
        return n;
    }
    void chip(const uint8_t *p, size_t n) { world.toChip.insert(world.toChip.end(), p, p + n); }
    void paused(bool, bool) { ++world.pauses; }
    void opening(unsigned plan) { world.plan = plan; }
};

static bool take(std::deque<uint8_t> &q, Bytes &packet)
{
    if (q.empty()) return false;
    const unsigned header = q[0] == 4 ? 3 : q[0] == 2 ? 5 : 4;
    if (q.size() < header) return false;
    const unsigned size = header + (q[0] == 4 ? q[2] : q[0] == 2 ? q[3] | q[4] << 8 : q[3]);
    if (q.size() < size) return false;
    packet.assign(q.begin(), q.begin() + size);
    q.erase(q.begin(), q.begin() + size);
    return true;
}

// The chip: answers after a while, and drops a young link when a search runs at its sixth event.
struct Chip {
    std::deque<Bytes> out;
    std::deque<std::pair<uint64_t, Bytes>> answers;
    uint64_t inquiryEnd = 0, linkAt = 0;
    bool inquiry = false, scan = false, wanted = false, link = false, checked = true;
    unsigned lived = 0, lost = 0, inquiries = 0, longest = 0;
    void done(uint16_t op, uint8_t status) { answers.push_back({world.now + upTo(3) * kMs, {4, 0x0e, 4, 1, uint8_t(op), uint8_t(op >> 8), status}}); }
    void status(uint16_t op, uint8_t status) { answers.push_back({world.now + upTo(3) * kMs, {4, 0x0f, 4, status, 1, uint8_t(op), uint8_t(op >> 8)}}); }
    void run()
    {
        Bytes p;
        while (take(world.toChip, p)) {
            if (p[0] == 2) { out.push_back(p); continue; }      // sends data back as it came
            CHECK(p[0] == 1);
            const uint16_t op = uint16_t(p[1] | p[2] << 8);
            longest = std::max<unsigned>(longest, unsigned(answers.size()) + 1);
            if (op == 0x0401) {
                status(op, inquiry ? 0x0c : 0);
                if (!inquiry) { inquiry = true; ++inquiries; inquiryEnd = world.now + p[7] * 1280 * kMs; }
            } else if (op == 0x0402) {
                done(op, inquiry ? 0 : 0x0c);
                inquiry = false;
            } else if (op == 0x2042) { scan = p[4]; done(op, 0); }
            else if (op == 0x2043) { wanted = true; status(op, 0); }
            else done(op, 0);
        }
        while (!answers.empty() && answers.front().first <= world.now) { out.push_back(answers.front().second); answers.pop_front(); }
        if (inquiry && world.now >= inquiryEnd) { inquiry = false; out.push_back({4, 1, 1, 0}); }
        if (wanted && upTo(30) == 0) {
            wanted = false; link = true; checked = false; linkAt = world.now;
            Bytes e = {4, 0x3e, 31, 0x0a, 0, 1, 0, 0};
            e.resize(34);
            out.push_back(e);
        }
        if (link && !checked && world.now >= linkAt + 60 * kMs) {
            checked = true;
            if (inquiry || scan) { ++lost; link = false; out.push_back({4, 5, 4, 0, 1, 0, 0x3e}); }
            else ++lived;
        }
    }
};

// macOS: searches without a break, connects from time to time, and wants each command answered once and in order.
struct Mac {
    std::deque<uint16_t> asked;
    uint64_t inquiryAt = 0;
    bool inquiry = false, scan = false, cancelling = false;
    unsigned searches = 0, data = 0, back = 0, live = 0;
    Bytes out;
    std::deque<Bytes> sent;
    void ask(uint16_t op, Bytes p)
    {
        asked.push_back(op);
        const uint8_t head[] = {1, uint8_t(op), uint8_t(op >> 8), uint8_t(p.size())};
        out.insert(out.end(), head, head + 4);
        out.insert(out.end(), p.begin(), p.end());
    }
    void run()
    {
        Bytes p;
        while (take(world.toMac, p)) {
            if (p[0] == 2) { CHECK(!sent.empty() && sent.front() == p); sent.pop_front(); ++back; continue; }
            CHECK(p[0] == 4);
            if (p[1] == 0x0f || p[1] == 0x0e) {
                const uint16_t op = uint16_t(p[1] == 0x0f ? p[5] | p[6] << 8 : p[4] | p[5] << 8);
                CHECK(!asked.empty() && asked.front() == op);
                asked.pop_front();
                if (op == 0x0401) CHECK(p[1] == 0x0f && p[3] == 0 && inquiry);
                if (op == 0x0402) { CHECK(p[1] == 0x0e); if (!p[6]) inquiry = false; cancelling = false; }
            } else if (p[1] == 1) {
                CHECK(inquiry);
                inquiry = false;
            } else if (p[1] == 0x3e) live = 1;
            else if (p[1] == 5) live = 0;
        }
        if (inquiry) CHECK(world.now < inquiryAt + 4 * 1280 * kMs + 200 * kMs);        // it ends in its time
        if (!asked.empty()) return;
        switch (upTo(400)) {
        case 0: if (!scan) { scan = true; ask(0x2042, {1, 0, 0, 0, 0, 0}); } break;
        case 1: if (scan && !upTo(20)) { scan = false; ask(0x2042, {0, 0, 0, 0, 0, 0}); } break;
        case 2: if (!live) { live = 1; ask(0x2043, Bytes(10)); } break;
        case 3: ask(0x0c14, {}); break;
        case 4: if (inquiry && !cancelling && !upTo(3)) { cancelling = true; ask(0x0402, {}); } break;
        case 5: case 6: {
            Bytes d = {2, 1, 0, 0, 0};
            d.resize(5 + upTo(600), uint8_t(rnd()));
            d[3] = uint8_t(d.size() - 5); d[4] = uint8_t((d.size() - 5) >> 8);
            out.insert(out.end(), d.begin(), d.end());
            sent.push_back(d);
            ++data;
            break;
        }
        default: if (!inquiry && !cancelling) { inquiry = true; ++searches; inquiryAt = world.now; ask(0x0401, {0x33, 0x8b, 0x9e, 4, 0}); }
        }
    }
};

// A14BtConnect.h: what reaches the chip when macOS opens links that die, and what macOS hears of the chip's radio modes.
static void connecting()
{
    a14::BtPause<Side> pause{Side{}};
    const auto send = [&](Bytes c) {
        world = World{};
        for (const uint8_t b : c) pause.fromMac(&b, 1, 1);
        Bytes out(world.toChip.begin(), world.toChip.end());
        return out;
    };
    const auto hear = [&](Bytes e) {
        world = World{};
        CHECK(pause.fromChip(e.data(), e.size(), 1) == e.size());
        pause.step(1);
        return Bytes(world.toMac.begin(), world.toMac.end());
    };
    CHECK(send({1, 0x6d, 0x0c, 2, 1, 1}) == (Bytes{1, 0x6d, 0x0c, 2, 1, 0}));
    CHECK(hear({4, 0x0e, 12, 1, 3, 0x20, 0, 0xff, 0xf9, 1, 0xff, 0x8e, 0, 0, 0}) == (Bytes{4, 0x0e, 12, 1, 3, 0x20, 0, 0xff, 0xf8, 1, 0xff, 0x8e, 0, 0, 0}));
    const Bytes other = {4, 0x0e, 12, 1, 0x1c, 0x20, 0, 0xff, 0xf9, 1, 0xff, 0x8e, 0, 0, 0};
    CHECK(hear(other) == other);
    const Bytes add = {1, 0x11, 0x20, 7, 1, 1, 2, 3, 4, 5, 6}, remove = {1, 0x12, 0x20, 7, 1, 1, 2, 3, 4, 5, 6};
    const Bytes mac = {0x48, 0, 0x48, 0, 8, 0, 0x18, 0, 0, 0, 0x48, 0, 2, 0, 12, 0}, linux = {0x60, 0, 0x60, 0, 0x18, 0, 0x28, 0, 0, 0, 0x2a, 0, 0, 0, 0, 0};
    for (unsigned k = 0; k < 10; ++k) {
        CHECK(send(add) == add);
        Bytes open = {1, 0x43, 0x20, 42, 1, 0, 0, 0, 0, 0, 0, 0, 0, 3};
        open.insert(open.end(), mac.begin(), mac.end());
        open.insert(open.end(), mac.begin(), mac.end());
        const Bytes got = send(open);
        const unsigned plan = k / 2 % 4;
        Bytes want = {1, 0x43, 0x20, 26, uint8_t(plan < 2), uint8_t(plan == 3), 0, 0, 0, 0, 0, 0, 0, 1};
        if (plan >= 2) std::copy(add.begin() + 4, add.end(), want.begin() + 6);
        const Bytes &values = plan ? linux : mac;
        want.insert(want.end(), values.begin(), values.end());
        CHECK(got == want && world.plan == plan);
        CHECK(send(remove) == remove);
        // Another end of a link leaves the plan alone.
        (void)hear({4, 5, 4, 0, 1, 0, 0x13});
        (void)hear({4, 5, 4, 0, 1, 0, 0x3e});
    }
    // Two devices on the list: no single address to use. The third plan it is.
    for (unsigned k = 0; k < 2; ++k) (void)hear({4, 5, 4, 0, 1, 0, 0x3e});
    (void)send(add);
    (void)send(add);
    Bytes open = {1, 0x43, 0x20, 26, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    open.insert(open.end(), mac.begin(), mac.end());
    const Bytes got = send(open);
    CHECK(world.plan == 2 && got[4] == 1 && got[7] == 0);
}

int main()
{
    connecting();
    using Pause = a14::BtPause<Side>;
    unsigned lived = 0;
    for (unsigned round = 0; round < 12; ++round) {
        world = World{};
        Pause pause{Side{}};
        Chip chip;
        Mac mac;
        Bytes in;
        const unsigned piece = round % 4 == 0 ? 1 : round % 4 == 1 ? 7 : 1000;
        uint64_t linkAt = 0;
        for (unsigned step = 0; step < 300000; ++step, world.now += kMs) {
            world.macRoom = round & 1 ? upTo(300) : 1u << 20;
            chip.run();
            for (const Bytes &b : chip.out) in.insert(in.end(), b.begin(), b.end());
            chip.out.clear();
            for (unsigned k = 0; k < 1000 && !in.empty(); ++k) {
                const size_t n = std::min<size_t>(in.size(), 1 + upTo(piece - 1));
                const Bytes part(in.begin(), in.begin() + long(n));
                const size_t used = pause.fromChip(part.data(), n, world.now);
                in.erase(in.begin(), in.begin() + long(used));
                if (used < n) break;
            }
            pause.step(world.now);
            mac.run();
            for (size_t most = 300; most && !pause.busy() && !mac.out.empty();) {      // what 3 Mbaud carry in a millisecond
                const size_t n = std::min<size_t>({mac.out.size(), most, 1 + upTo(piece - 1)});
                most -= n;
                const Bytes part(mac.out.begin(), mac.out.begin() + long(n));
                pause.fromMac(part.data(), n, world.now);
                mac.out.erase(mac.out.begin(), mac.out.begin() + long(n));
            }
            pause.step(world.now);
            CHECK(pause.deadline() > world.now || pause.deadline() == 0);
            // The link ends after a time, so that the next one meets a search again.
            if (chip.link && chip.checked) {
                if (!linkAt) linkAt = world.now;
                if (world.now > linkAt + 40000 * kMs) { chip.link = false; linkAt = 0; chip.out.push_back({4, 5, 4, 0, 1, 0, 0x13}); }
            }
        }
        CHECK(chip.lost == 0 && chip.lived >= 4 && chip.longest == 1);
        CHECK(mac.searches > 40 && chip.inquiries > 5 && chip.inquiries < mac.searches && mac.back + 5 > mac.data && mac.back > 500);
        lived += chip.lived;
    }
    // Noise: no look past an end, and no endless loop.
    {
        world.noise = true;
        Pause pause{Side{}};
        for (unsigned i = 0; i < 300000; ++i) {
            Bytes b(1 + upTo(20));
            for (uint8_t &x : b) x = uint8_t(upTo(3) ? rnd() % 6 : rnd());
            world.now += kMs * upTo(200);
            world.macRoom = 1u << 20;
            upTo(1) ? pause.fromMac(b.data(), b.size(), world.now) : (void)pause.fromChip(b.data(), b.size(), world.now);
            pause.step(world.now);
            if (upTo(5000) == 0) pause.reset();
            world.toMac.clear();
            world.toChip.clear();
        }
    }
    std::printf("a14-bluetooth-pause: PASS (%u links lived)\n", lived);
}
