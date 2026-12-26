// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-sound-graph.cpp && ./a.out
#include "A14Smmu.h"
#include "A14SoundGraph.h"
#include "A14SoundRing.h"
#include "../tools/silent-output/loud.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

using G = a14::SoundGraph;
using Packet = std::vector<uint32_t>;

// The answers of the audio processor.
static Packet reply(const Packet &q, uint32_t what, Packet payload)
{
    Packet p{uint32_t(24 + 4 * payload.size()) << 8 | 0x60, 3 | 2 << 8, q[3], 0x2001, q[4], what};
    p.insert(p.end(), payload.begin(), payload.end());
    return p;
}
static Packet good(const Packet &q) { return q[5] == G::kMap ? reply(q, G::kMapped, {0x77}) : reply(q, G::kResult, {q[5], 0}); }

struct Smmu {
    std::map<uint32_t, uint32_t> r{{0x20, 1u << 30 | 0xff}, {0x24, 6u << 28 | 40}};
    bool deaf = false;
    std::vector<uint32_t> order;
    uint32_t read(uint32_t at) { return r[at]; }
    void write(uint32_t at, uint32_t v) { order.push_back(at); if (!deaf) r[at] = v; }
};

int main()
{
    // Built once, then played and stopped twice.
    G g(0x957fa000);
    uint32_t out[G::kMost], now = 0, commands = 0;
    std::vector<uint32_t> steps;
    for (int turn = 0; turn < 2; ++turn) {
        while (g.step != G::kRunning) {
            const uint32_t n = g.next(++now, out);
            CHECK(n >= 10 && n <= G::kMost && out[0] == (4 * n << 8 | 0x60) && !g.next(now, out + 0) && !g.failed);
            const Packet q(out, out + n);
            CHECK(q[1] == 0x302 && q[2] == 0x2001);
            if (q[5] == G::kMap) CHECK(q[6] == 0x10003 && q[8] == 0x957fa000 && q[9] == 1 && q[10] == 0x2000);
            else CHECK(q[9] == 4 * (n - 10));
            if (q[5] == G::kPrepare || q[5] == G::kStart) steps.push_back(q[5] << 16 | q[15]);
            // Somebody else's answers change nothing.
            Packet other = good(q);
            other[4]++;
            CHECK(!g.answer(other.data(), uint32_t(other.size())) && !g.answer(other.data(), 3));
            const Packet a = good(q);
            CHECK(g.answer(a.data(), uint32_t(a.size())));
            ++commands;
        }
        CHECK(g.queued == g.played);
        std::vector<Packet> sent;
        while (g.wantsPiece()) sent.emplace_back(out, out + g.piece(out));
        CHECK(sent.size() == G::kPieces);
        for (uint32_t i = 0; i < 40; ++i) {
            const Packet q = sent[i];
            CHECK(q[3] == 0x6001 && q[5] == G::kWrite && q[8] == 0x77 && q[9] == G::kPieceBytes && q[7] == 1);
            CHECK(q[6] == 0x957fa000 + (g.played % G::kPieces) * G::kPieceBytes && q.size() == 17);
            const Packet a = reply(q, G::kWritten, {q[6], q[7], q[8], 0});
            CHECK(g.answer(a.data(), uint32_t(a.size())) && !g.answer(a.data(), uint32_t(a.size())) && g.wantsPiece());
            sent.emplace_back(out, out + g.piece(out));
        }
        g.stop();
        CHECK(g.step == G::kStopStream && !g.wantsPiece());
        for (uint32_t half : {G::kStream, G::kDevice}) {
            const Packet q(out, out + g.next(++now, out)), a = good(q);
            CHECK(q[5] == G::kStop && q[15] == half && g.answer(a.data(), uint32_t(a.size())));
        }
        CHECK(g.step == G::kUp && g.played == g.queued);
    }
    CHECK(commands == 6 + 4 + 4);
    // The speakers' half goes first.
    CHECK((steps == std::vector<uint32_t>{0x10014005, 0x10014001, 0x10024005, 0x10024001, 0x10014005, 0x10014001, 0x10024005, 0x10024001}));

    // The headphones' way shares nothing with the speakers' one.
    G e(0x957f8000, a14::sound::kPlayEar);
    const auto has = [](const Packet &p, std::vector<uint32_t> part) { return std::search(p.begin(), p.end(), part.begin(), part.end()) != p.end(); };
    while (e.step != G::kRunning) {
        const Packet q(out, out + e.next(1, out)), a = good(q);
        for (uint32_t w : q) CHECK(w != G::kStream && w != G::kDevice && w != G::kBuffers && w != G::kDecoder && w != G::kConverter && w != G::kSpeakers);
        if (e.step == G::kSetDevice) CHECK(has(q, {G::kEar, 0x08001063}) && has(q, {1, 1, 3}));
        CHECK(e.answer(a.data(), uint32_t(a.size())));
    }
    const Packet q(out, out + e.piece(out));
    CHECK(q[3] == G::kEarBuffers && q[6] == 0x957f8000);
    Packet late = reply(q, G::kWritten, {q[6], q[7], q[8], 0});
    late[4] = 0x1000;  // the speakers' first piece
    CHECK(!e.answer(late.data(), uint32_t(late.size())));
    late[4] = q[4];
    CHECK(e.answer(late.data(), uint32_t(late.size())) && e.played == 1);

    // Every refusal ends it, and so does silence.
    for (uint32_t bad = 0; bad < 10; ++bad) for (bool silent : {false, true}) {
        G h(0x957fa000);
        for (uint32_t i = 0; i < 10 && !h.failed; ++i) {
            const Packet q(out, out + h.next(5, out));
            Packet a = i == bad ? reply(q, G::kResult, {q[5], 9}) : good(q);
            if (i == bad && silent) { CHECK(!h.next(5 + G::kPatienceMs - 1, out) && !h.failed && !h.next(5 + G::kPatienceMs, out)); break; }
            CHECK(h.answer(a.data(), uint32_t(a.size())));
        }
        CHECK(h.failed == (silent ? ~0u : 9u) && !h.next(9999, out) && !h.wantsPiece());
    }

    // The firmware's translation.
    Smmu s;
    s.r[0x800] = 0x80000000 | 0x7f0000 | 0x400;  // somebody else
    s.r[0xc00] = 3;
    CHECK(a14::smmuLetThrough(s, 0x1001) == a14::kSmmuDone && s.r[0x804] == 0x80001001 && s.r[0xc04] == 39);
    CHECK(s.r[0x1000 + 4 * 39] == 0x10000 && s.r[0x1800 + 4 * 39] == 1 && s.r[(128 + 39) << 12] == 0 && s.r[0x800] == 0x807f0400);
    CHECK(s.order.back() == 0x804 && s.order[s.order.size() - 2] == 0xc04);  // the target before the match
    CHECK(a14::smmuLetThrough(s, 0x1001) == a14::kSmmuThere && a14::smmuLetThrough(s, 0x1081) == a14::kSmmuDone && s.r[0x808] == 0x80001081);
    const auto before = s.r;
    CHECK(a14::smmuLetThrough(s, 0x47f) == a14::kSmmuOther && s.r == before);
    Smmu busy;
    busy.r[(128 + 39) << 12] = 1;
    CHECK(a14::smmuLetThrough(busy, 0x1001) == a14::kSmmuOdd && busy.order.empty());
    Smmu full;
    for (uint32_t i = 0; i < 128; ++i) full.r[0x800 + 4 * i] = 0x80000000 | i;
    CHECK(a14::smmuLetThrough(full, 0x1001) == a14::kSmmuFull && full.order.empty());
    Smmu deaf;
    deaf.deaf = true;
    CHECK(a14::smmuLetThrough(deaf, 0x1001) == a14::kSmmuRefused && deaf.order.back() != 0x800);
    Smmu none;
    none.r.clear();
    CHECK(a14::smmuLetThrough(none, 0x1001) == a14::kSmmuOdd && none.order.empty());

    // The ring. Nothing comes out before there is a cycle and 30 ms, then all of it, in order.
    using R = a14::SoundRing;
    std::vector<uint32_t> room(R::kFrames), in(R::kFrames), got(480);
    R ring(room.data());
    uint32_t put = 0, want = 0;
    const auto write = [&](uint32_t n, uint32_t cycle) { for (uint32_t i = 0; i < n; ++i) in[i] = put++; ring.write(in.data(), n, cycle); };
    const auto take = [&](bool empty) {
        if (!ring.take(got.data(), 480, empty)) return false;
        for (uint32_t v : got) if (v != want++) std::abort();
        return true;
    };
    for (int i = 0; i < 3; ++i) { write(512, 512); CHECK(!take(true)); }
    write(512, 512);
    CHECK(take(true) && take(false) && take(false) && take(false) && !take(false) && ring.gaps == 0);
    // macOS every 512 frames, the processor every 480: it never runs dry and holds the same amount.
    uint32_t most = 0;
    ring.clear();
    want = put;
    for (uint32_t t = 0, held = 0, heard = 0; t < 4800000; t += 32) {
        if (t % 512 == 0) write(512, 512);
        if (t % 480 == 0 && held) { --held; ++heard; }
        while (held < G::kPieces && take(!held)) ++held;
        const uint32_t all = ring.count() + 480 * held;
        if (all > most) most = all;
        CHECK(!heard || held);
    }
    CHECK(!ring.gaps && !ring.dropped && most <= 1440 + 2 * 512);
    // It runs dry: one gap, then it waits again.
    while (take(false)) {}
    CHECK(!take(true) && !take(true) && ring.gaps == 1);
    write(480, 512);
    CHECK(!take(true));
    // Too much: the newest stays.
    write(8192, 512);
    want = put - 1952;
    CHECK(take(true) && ring.dropped > 0);
    // Full: the rest finds no room.
    ring.clear();
    ring.dropped = 0;
    write(R::kFrames, 4096);
    write(100, 4096);
    CHECK(ring.dropped == 100 && ring.count() == R::kFrames);
    ring.clear();
    CHECK(!ring.count());
    // Two threads.
    want = put;
    ring.dropped = 0;
    std::thread writer([&] {
        std::vector<uint32_t> some(500);
        for (uint32_t i = 0; i < 4000; ++i) {
            for (uint32_t &v : some) v = put++;
            while (ring.count() > 3000) std::this_thread::yield();
            ring.write(some.data(), 500, 500);
        }
    });
    for (uint32_t i = 0; i < 4000 * 500 / 480;) if (take(false)) ++i; else std::this_thread::yield();
    writer.join();
    CHECK(!ring.dropped);

    // The plug-in's numbers.
    for (float v = 0; v <= 1; v += 0.01f) CHECK(std::fabs(toScalar(toDb(v)) - v) < 0.001f);
    CHECK(toDb(0) == -49 && toDb(1) == 0 && toDb(0.5f) == -12.25f && toDb(NAN) == -49 && toScalar(5) == 1 && toScalar(-90) == 0);
    const float loud[] = {0, 1, -1, 3, -3, 0.5f, NAN};
    int16_t wire[7];
    toWire(wire, loud, 7, false);
    CHECK(!wire[0] && wire[1] == 32767 && wire[2] == -32767 && wire[3] == 32767 && wire[4] == -32767 && wire[5] == 16384 && wire[6] == -32767);
    toWire(wire, loud, 7, true);
    CHECK(!wire[1] && !wire[6]);
    // The boost. It returns the level of a tone that comes out, once it has settled.
    const auto tone = [](Loud &l, float hertz, float size, float db, bool ear, float &most) {
        double sum = 0;
        most = 0;
        for (uint32_t block = 0; block < 100; ++block) {
            float in2[1024], out2[1024];
            for (uint32_t i = 0; i < 512; ++i) in2[2 * i] = in2[2 * i + 1] = size * float(std::sin(2 * M_PI * hertz * (block * 512 + i) / 48000));
            ::loud(&l, out2, in2, 512, db, ear);
            for (float v : out2) most = std::fmax(most, std::fabs(v));
            if (block >= 50) for (float v : out2) sum += double(v) * v;
        }
        return float(10 * std::log10(sum / 51200 * 2));
    };
    Loud l;
    float top;
    loudClear(&l);
    CHECK(std::fabs(tone(l, 1000, 0.1f, 9, false, top) + 11) < 0.1f);   // -20 dB comes out at -11
    loudClear(&l);
    CHECK(std::fabs(tone(l, 1000, 0.1f, -5, false, top) + 20) < 0.1f);  // and as it is in the lower part
    loudClear(&l);
    CHECK(std::fabs(tone(l, 1000, 1, 9, false, top)) < 0.2f && top <= 1);  // a loud one stays below full scale
    loudClear(&l);
    CHECK(tone(l, 30, 0.1f, 9, false, top) < -30);
    loudClear(&l);
    CHECK(std::fabs(tone(l, 30, 0.1f, 9, true, top) + 20) < 0.1f);      // headphones: nothing changes
    // Peaks out of nowhere never need the last resort, and nothing odd gets stuck.
    loudClear(&l);
    std::srand(2);
    for (uint32_t block = 0; block < 2000; ++block) {
        float in2[128], out2[128];
        const float size = std::rand() % 8 ? 0.05f : 1;
        for (float &v : in2) v = size * (float(std::rand()) / float(RAND_MAX) * 2 - 1);
        for (uint32_t i = 0; i < 64; ++i) {
            ::loud(&l, out2 + 2 * i, in2 + 2 * i, 1, 9, false);
            CHECK(std::fabs(l.late[l.at][0] * float(l.sum / kAhead)) < 1.0001f);
        }
        for (float v : out2) CHECK(std::fabs(v) <= 1);
    }
    CHECK(std::fabs(l.sum - [&] { double s = 0; for (float v : l.even) s += v; return s; }()) < 1e-3);
    float bad[2] = {NAN, INFINITY}, good2[2];
    ::loud(&l, good2, bad, 1, 9, false);
    CHECK(tone(l, 1000, 0.1f, 9, false, top) > -11.2f);
    std::puts("A14 sound graph PASS");
}
