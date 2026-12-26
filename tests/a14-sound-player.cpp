// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-sound-player.cpp && ./a.out
#include "A14SoundPlayer.h"
#include "a14-headphones-fake.h"
#include <cstdio>
#include <deque>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
using G = a14::SoundGraph;

struct Bus : Chip {
    uint32_t cleaned = 0;
    void clean(const void *, uint32_t bytes) { cleaned += bytes; }
    template<class... T> void say(const char *, T...) {}
};

// The laptop: macOS hands over 512 frames at a time, the audio processor plays 480 in 10 ms, and the driver's thread comes by every 3 ms.
struct Laptop {
    Bus bus;
    std::vector<uint32_t> memory = std::vector<uint32_t>(G::kPieces * G::kPieceFrames), memory2 = memory, ring = std::vector<uint32_t>(a14::SoundRing::kFrames);
    a14::SoundPlayer<Bus> player{bus, 0x957fe000, memory.data(), 0x957fa000, memory2.data(), ring.data()};
    std::deque<std::vector<uint32_t>> queue;   // pieces with the processor
    std::vector<uint32_t> heard;
    uint32_t us = 0, frame = 0, macUs = 0, doneUs = 0, starts = 0, stops = 0, loose = 0, right = 0, wrong = 0;
    uint64_t looked = 0;
    bool plays = false, dead = false, refuses = false, macPlays = false;

    void answer(const uint32_t *q) {
        const uint32_t a[8] = {(q[5] == G::kMap ? 28u : 32u) << 8 | 0x60, 0x203, q[3], 0x2001, q[4],
                               q[5] == G::kMap ? G::kMapped : G::kResult, q[5] == G::kMap ? 0x77 : q[5], refuses ? 9u : 0u};
        player.graph().answer(a, q[5] == G::kMap ? 7 : 8);
    }
    void step() {
        us += 1000;
        if (plays && !dead && us - doneUs >= 10000) {
            doneUs += 10000;
            if (!queue.empty()) {
                const auto q = queue.front();
                queue.pop_front();
                const bool ear = q[3] == G::kEarBuffers;
                const uint32_t *piece = ear ? memory2.data() + (q[6] - 0x957fa000) / 4 : memory.data() + (q[6] - 0x957fe000) / 4;
                (ear ? bus.heard() : bus.amps[1][0x3430]) ? ++right : ++wrong;
                heard.insert(heard.end(), piece, piece + 480);
                const uint32_t a[10] = {40 << 8 | 0x60, 0x203, q[3], 0x2001, q[4], G::kWritten, q[6], q[7], q[8], 0};
                player.graph().answer(a, 10);
            } else heard.push_back(0);
        }
        if (macPlays && player.playing && us - macUs >= 10667) {
            macUs = us - macUs > 30000 ? us : macUs + 10667;
            uint32_t some[512];
            for (uint32_t &v : some) v = ++frame;
            player.ring.write(some, 512, 512);
        }
        if (us % 3000) return;
        if (player.jack && us - looked >= 100000) {
            looked = us;
            bus.us = us;
            player.jack->changed();
        }
        uint32_t out[G::kMost];
        while (const uint32_t n = player.next(us / 1000, out)) {
            if (out[5] == G::kWrite) { queue.emplace_back(out, out + n); continue; }
            if (out[5] == G::kStart && (out[15] == G::kStream || out[15] == G::kEarStream)) {
                plays = true, ++starts, doneUs = us;
                loose += out[15] == G::kStream ? !bus.amps[1][0x3430] : !bus.heard();
            }
            if (out[5] == G::kStop && (out[15] == G::kStream || out[15] == G::kEarStream)) {
                plays = false, ++stops, queue.clear();
                loose += bus.amps[1][0x3430] || bus.amps[2][0x3430] || bus.heard();
            }
            answer(out);
        }
    }
    void run(uint32_t ms) { while (ms--) step(); }
};

int main()
{
    static Laptop l;
    l.run(100);
    CHECK(l.player.graph().step == G::kUp && !l.starts && !l.bus.awake() && !l.player.busy());  // set up, but silent
    // macOS plays for two seconds.
    l.player.asked = -20;
    l.player.wanted = 1;
    l.run(10);
    CHECK(l.player.playing && l.starts == 1 && l.bus.awake() && l.bus.reg(a14::kSpeaker, 0x414) == uint32_t(-23 & 0xff));
    l.macPlays = true;
    l.run(2000);
    // Everything is heard, in order and without a hole.
    uint32_t at = 0;
    while (at < l.heard.size() && !l.heard[at]) ++at;
    CHECK(at < 10 && l.heard.size() > 90000 && !l.player.ring.gaps && !l.player.ring.dropped);
    for (uint32_t i = at; i < l.heard.size(); ++i) CHECK(l.heard[i] == i - at + 1);
    // The volume follows, up to Linux's limit.
    l.player.asked = 0;
    l.run(5);
    CHECK(l.bus.reg(a14::kSpeaker, 0x414) == 0xfd && l.bus.reg(a14::kSpeaker, 0x494) == 0xfd);
    // A pause of a second leaves the amplifiers on, a longer one does not.
    l.macPlays = false;
    l.player.wanted = 0;
    l.run(1000);
    CHECK(l.player.playing && l.bus.awake() && l.queue.empty());
    l.player.wanted = 1;
    l.macPlays = true;
    l.run(500);
    CHECK(l.starts == 1 && l.player.ring.gaps == 1);
    l.macPlays = false;
    l.player.wanted = 0;
    l.run(3100);
    CHECK(!l.player.playing && !l.bus.amps[1][0x3430] && !l.bus.amps[2][0x3430] && l.stops == 1 && !l.player.busy() && l.player.graph().step == G::kUp);
    // And again, with the same bus and another volume.
    l.player.asked = -30;
    l.player.wanted = 1;
    l.run(20);
    CHECK(l.bus.amps[1][0x3430] == 1 && l.bus.amps[2][0x3430] == 1 && l.bus.openings == 1 && !l.bus.ignored);
    CHECK(l.bus.reg(a14::kSpeaker, 0x414) == uint32_t(-33 & 0xff));
    CHECK(l.player.playing && l.starts == 2 && l.bus.awake() && !l.loose && !l.bus.loudEarly && !l.bus.early);
    l.macPlays = true;
    l.run(500);
    // The audio processor stops answering: silence, and the amplifiers go off.
    l.dead = true;
    l.run(2100);
    CHECK(l.player.broken && !l.player.playing && !l.bus.awake());

    // An amplifier that lost its number meanwhile: the bus starts afresh.
    static Laptop lost;
    lost.player.wanted = 1;
    lost.run(50);
    lost.player.wanted = 0;
    lost.run(3200);
    CHECK(lost.stops == 1);
    lost.bus.numbered = false;
    lost.player.wanted = 1;
    lost.run(50);
    CHECK(lost.player.playing && lost.starts == 2 && lost.bus.openings == 2 && lost.bus.amps[1][0x3430] == 1 && lost.bus.amps[2][0x3430] == 1);

    // Headphones: plugged in and out while macOS plays, and in while it is silent.
    static Laptop h;
    static a14::Headphones<Bus> jack(h.bus);
    CHECK(jack.open());
    h.player.jack = &jack;
    h.player.asked = -20;
    h.player.wanted = 1;
    h.macPlays = true;
    h.run(1000);
    CHECK(h.starts == 1 && h.bus.amps[1][0x3430] && !h.bus.heard());
    for (uint32_t i = 0; i < 3; ++i) {
        h.bus.inJack = true;
        h.run(600);
        CHECK(h.player.playing && h.bus.heard() && !h.bus.amps[1][0x3430] && !h.bus.amps[2][0x3430] && h.bus.reg(a14::kReceive, 0x414) == uint32_t(-20 & 0xff));
        h.run(500);
        h.bus.inJack = false;
        h.run(600);
        CHECK(h.player.playing && !h.bus.heard() && h.bus.amps[1][0x3430] == 1 && h.bus.amps[2][0x3430] == 1);
        h.run(500);
    }
    CHECK(h.starts == 7 && h.stops == 6 && !h.loose && !h.wrong && h.right > 600 && !h.bus.loudEarly && !h.player.broken);
    h.player.wanted = 0;
    h.macPlays = false;
    h.run(3200);
    h.bus.inJack = true;
    h.run(300);
    CHECK(!h.player.playing && !h.bus.heard() && !h.player.busy() && h.starts == 7);
    h.player.wanted = 1;
    h.run(50);
    CHECK(h.player.playing && h.bus.heard() && h.starts == 8);
    // The chip falls silent: the speakers take over, and stay.
    h.bus.deafChip = true;
    h.player.wanted = 0;
    h.run(3200);
    h.player.wanted = 1;
    h.run(50);
    CHECK(h.player.playing && h.bus.amps[1][0x3430] == 1 && !h.player.broken && h.starts == 9);

    static Laptop refused;
    refused.refuses = true;
    refused.player.wanted = 1;
    refused.run(50);
    CHECK(refused.player.broken && !refused.bus.awake() && !refused.starts);

    static Laptop deaf;
    deaf.bus.busWorks = false;
    deaf.player.wanted = 1;
    deaf.run(50);
    CHECK(deaf.player.broken && !deaf.bus.awake() && !deaf.starts);
    std::puts("A14 sound player PASS");
}
