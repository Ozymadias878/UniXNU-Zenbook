// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-hdmi-sound.cpp && ./a.out
#include "A14HdmiSound.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
using G = a14::SoundGraph;

struct Bus {
    uint32_t cleaned = 0;
    void clean(const void *, uint32_t bytes) { cleaned += bytes; }
    template<class... T> void say(const char *, T...) {}
};

// The DisplayPort controller's side.
static bool linked = true, sends;
static uint32_t turns;
static bool lanes(bool on)
{
    ++turns;
    if (!linked) return false;
    sends = on;
    return true;
}

// As in a14-sound-player.cpp: macOS hands over 512 frames at a time, the audio processor plays 480 in 10 ms, the driver's thread comes by every 3 ms.
struct Laptop {
    Bus bus;
    std::vector<uint32_t> memory = std::vector<uint32_t>(G::kPieces * G::kPieceFrames), ring = std::vector<uint32_t>(a14::SoundRing::kFrames);
    a14::HdmiSound<Bus> sound{bus, 0x957f6000, memory.data(), ring.data()};
    std::deque<std::vector<uint32_t>> queue;
    std::vector<uint32_t> heard;
    uint32_t us = 0, frame = 0, macUs = 0, doneUs = 0, starts = 0, stops = 0, commands = 0, lost = 0, offered = 1;
    bool plays = false, dead = false, refuses = false, macPlays = false;

    Laptop() { sound.lanes = lanes; sound.offered = &offered; }
    void step() {
        us += 1000;
        if (plays && !dead && us - doneUs >= 10000) {
            doneUs += 10000;
            if (!queue.empty()) {
                const auto q = queue.front();
                queue.pop_front();
                const uint32_t *piece = memory.data() + (q[6] - 0x957f6000) / 4;
                lost += !sends;
                heard.insert(heard.end(), piece, piece + 480);
                const uint32_t a[10] = {40 << 8 | 0x60, 0x203, q[3], 0x2001, q[4], G::kWritten, q[6], q[7], q[8], 0};
                sound.answer(a, 10);
            } else heard.push_back(0);
        }
        if (macPlays && sound.playing && us - macUs >= 10667) {
            macUs = us - macUs > 30000 ? us : macUs + 10667;
            uint32_t some[512];
            for (uint32_t &v : some) v = ++frame;
            sound.ring.write(some, 512, 512);
        }
        if (us % 3000) return;
        uint32_t out[G::kMost];
        while (const uint32_t n = sound.next(us / 1000, out)) {
            if (out[5] == G::kWrite) { queue.emplace_back(out, out + n); continue; }
            ++commands;
            if (out[5] == G::kStart && out[15] == G::kHdmiStream) plays = true, ++starts, doneUs = us, lost += !sends;
            if (out[5] == G::kStop && out[15] == G::kHdmiStream) plays = false, ++stops, queue.clear(), lost += !sends;
            const uint32_t a[8] = {(out[5] == G::kMap ? 28u : 32u) << 8 | 0x60, 0x203, out[3], 0x2001, out[4],
                                   out[5] == G::kMap ? G::kMapped : G::kResult, out[5] == G::kMap ? 0x77 : out[5], refuses ? 9u : 0u};
            sound.answer(a, out[5] == G::kMap ? 7 : 8);
        }
    }
    void run(uint32_t ms) { while (ms--) step(); }
};

int main()
{
    // Its way through the audio processor shares nothing with the other two, and names DisplayPort controller 2.
    G g(0x957f6000, a14::sound::kPlayHdmi);
    uint32_t out[G::kMost];
    bool named = false;
    while (g.step != G::kRunning) {
        const std::vector<uint32_t> q(out, out + g.next(1, out));
        CHECK(!q.empty());
        for (uint32_t w : q)
            for (uint32_t other : {G::kStream, G::kDevice, G::kBuffers, G::kDecoder, G::kConverter, G::kSpeakers, G::kEarStream, G::kEarDevice, G::kEarBuffers,
                                   G::kEarDecoder, G::kEarConverter, G::kEar}) CHECK(w != other);
        const std::vector<uint32_t> screen = {G::kHdmi, 0x08001154, 16, 0, 0, 0, 2};
        named |= std::search(q.begin(), q.end(), screen.begin(), screen.end()) != q.end();
        const uint32_t a[8] = {(q[5] == G::kMap ? 28u : 32u) << 8 | 0x60, 0x203, q[3], 0x2001, q[4], q[5] == G::kMap ? G::kMapped : G::kResult,
                               q[5] == G::kMap ? 0x77 : q[5], 0};
        CHECK(g.answer(a, q[5] == G::kMap ? 7 : 8));
    }
    CHECK(named);

    // Nothing happens before macOS plays to it, and nothing without a screen.
    static Laptop l;
    l.offered = 0;
    l.run(100);
    l.sound.wanted = 1;
    l.run(100);
    CHECK(!l.commands && !turns && !l.sound.on);
    l.offered = 1;
    l.macPlays = true;
    l.run(2000);
    CHECK(l.sound.playing && l.sound.on && sends && l.starts == 1 && turns == 1);
    uint32_t at = 0;
    while (at < l.heard.size() && !l.heard[at]) ++at;
    CHECK(at < 10 && l.heard.size() > 90000 && !l.sound.ring.gaps && !l.sound.ring.dropped);
    for (uint32_t i = at; i < l.heard.size(); ++i) CHECK(l.heard[i] == i - at + 1);
    // A rest: the stream stops first, then the link's side.
    l.sound.wanted = 0;
    l.macPlays = false;
    l.run(3200);
    CHECK(!l.sound.playing && !l.sound.on && !sends && !l.sound.busy() && l.stops == 1 && !l.lost);
    l.sound.wanted = 1;
    l.macPlays = true;
    l.run(500);
    CHECK(l.sound.playing && l.starts == 2 && sends);
    // The screen goes: everything is off within 50 ms, and comes back with the next one while macOS still plays.
    for (uint32_t i = 0; i < 3; ++i) {
        l.offered = 0;
        l.run(50);
        CHECK(!l.sound.on && !sends && !l.sound.playing && l.stops == 2 + i && !l.sound.broken);
        l.run(4000);
        l.offered = 1;
        l.run(300);
        CHECK(l.sound.playing && sends && l.starts == 3 + i && !l.lost);
    }
    // Offered, but the link is down for a moment: it tries again.
    l.offered = 0;
    l.run(50);
    linked = false;
    l.offered = 1;
    l.run(100);
    CHECK(!l.sound.playing && !l.sound.on && !l.sound.broken);
    linked = true;
    l.run(50);
    CHECK(l.sound.playing && sends);
    // The audio processor falls silent.
    l.dead = true;
    l.run(2100);
    CHECK(l.sound.broken && !l.sound.playing && !l.sound.on && !sends);

    static Laptop refused;
    refused.refuses = true;
    refused.sound.wanted = 1;
    refused.run(50);
    CHECK(refused.sound.broken && !refused.sound.on && !refused.starts && !sends);
    std::puts("A14 HDMI sound PASS");
}
