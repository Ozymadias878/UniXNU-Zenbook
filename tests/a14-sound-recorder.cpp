// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-sound-recorder.cpp && ./a.out
#include "A14SoundRecorder.h"
#include "a14-headphones-fake.h"
#include "../tools/silent-output/samples.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
using G = a14::SoundGraph;

struct Bus : Chip {
    uint32_t flushed = 0;
    void flush(const void *, uint32_t bytes) { flushed += bytes; }
    template<class... T> void say(const char *, T...) {}
    // The microphones' clock runs, and both paths are open.
    bool needsSupply = false;  // the built-in ones' comes from the headphone chip
    bool hears() {
        if (needsSupply && ((chip[0x3022] & 0xff) != 0x50 || !(chip[0x3408] & 0x10) || (chip[0x3409] & 0xf0) != 0xf0)) return false;
        const auto v = [&](uint32_t r) { return reg(a14::kVoice, r); };
        return (v(0x84) & 0xf) == 1 && !(v(0x94) & 0x80) && (v(0x100) & 0xf0) == 0x10 && (v(0x108) & 0xf0) == 0x20 && !(v(0x104) & 1) && !(v(0x10c) & 1) &&
               (v(0x400) & 0x3f) == 0x24 && (v(0x480) & 0x3f) == 0x24 && (v(0x404) & 0xe6) == 0xc0 && (v(0x484) & 0xe6) == 0xc0 &&
               (v(0x418) & 3) == 1 && (v(0x498) & 3) == 1 && v(0x40c) == 16 && v(0x48c) == 16;
    }
};

// The laptop: the audio processor fills a piece every 10 ms, some of them not quite, and macOS takes 512 frames at a time.
struct Laptop {
    Bus bus;
    std::vector<uint32_t> memory = std::vector<uint32_t>(G::kPieces * G::kPieceFrames, 0xdeadbeef), memory2 = memory, ring = std::vector<uint32_t>(a14::SoundRing::kFrames);
    a14::SoundRecorder<Bus> recorder{bus, 0x957fc000, memory.data(), 0x957f8000, memory2.data(), ring.data()};
    std::deque<std::vector<uint32_t>> queue;
    std::vector<uint32_t> heard;
    uint32_t us = 0, frame = 0, macUs = 0, doneUs = 0, starts = 0, stops = 0, deafStarts = 0, missed = 0, pieces = 0;
    uint32_t bytesOff = 0, right = 0, wrong = 0;
    uint64_t looked = 0;
    bool records = false, dead = false, refuses = false, macTakes = false;

    void step() {
        us += 1000;
        if (records && !dead && us - doneUs >= 10000) {
            doneUs += 10000;
            if (!queue.empty()) {
                const auto q = queue.front();
                queue.pop_front();
                const bool ear = q[3] == G::kHeadsetBuffers;
                uint32_t *piece = ear ? memory2.data() + (q[6] - 0x957f8000) / 4 : memory.data() + (q[6] - 0x957fc000) / 4;
                (ear ? bus.micHeard() : bus.hears()) ? ++right : ++wrong;
                const uint32_t less = ++pieces % 3 ? 0 : 7;
                for (uint32_t i = 0; i < 480 - less; ++i) piece[i] = ++frame & 0xffff;
                const uint32_t a[21] = {84 << 8 | 0x60, 0x203, q[3], 0x2001, q[4], G::kHasRead, refuses ? 5u : 0u, q[6], q[7], q[8], 4 * (480 - less) + bytesOff, us * 7 + 1, 0};  // the time
                if (!recorder.answer(a, 21)) std::abort();
            }
        }
        if (macTakes && us - macUs >= 10667) {
            macUs = us - macUs > 30000 ? us : macUs + 10667;
            uint32_t some[512];
            if (recorder.ring.take(some, 512, true)) heard.insert(heard.end(), some, some + 512);
            else ++missed;
        }
        if (us % 3000) return;
        if (recorder.jack && us - looked >= 100000) {
            looked = us;
            bus.us = us;
            recorder.jack->changed();
            recorder.jack->checked(us / 1000);
        }
        uint32_t out[G::kMost];
        while (const uint32_t n = recorder.next(us / 1000, out)) {
            if (out[5] == G::kRead) {
                if (n != 14 || (out[3] != G::kRecordBuffers && out[3] != G::kHeadsetBuffers) || out[8] != 0x77 || out[9] != G::kPieceBytes) std::abort();
                queue.emplace_back(out, out + n);
                continue;
            }
            if (out[5] == G::kStart && (out[15] == G::kRecordStream || out[15] == G::kHeadsetStream)) {
                records = true, ++starts, doneUs = us;
                deafStarts += out[15] == G::kRecordStream && !bus.hears();
            }
            if (out[5] == G::kStop && (out[15] == G::kRecordStream || out[15] == G::kHeadsetStream)) { records = false; ++stops; queue.clear(); }
            const bool map = out[5] == G::kMap;
            const uint32_t a[8] = {(map ? 28u : 32u) << 8 | 0x60, 0x203, out[3], 0x2001, out[4], map ? G::kMapped : G::kResult, map ? 0x77 : out[5], 0};
            recorder.answer(a, map ? 7 : 8);
        }
    }
    void run(uint32_t ms) { while (ms--) step(); }
};

int main()
{
    // The packets, word for word as UniXNU-sheng's ar_open_mic_device and its fellows make them, with this laptop's numbers.
    const a14::SoundPlan &plan = a14::sound::kRecord;
    CHECK(plan.setUps == 4 && plan.setUp[0].n == plan.setUp[0].w[9] / 4 + 10);
    const auto has = [](const a14::SoundPacket &p, std::initializer_list<uint32_t> what) {
        for (uint32_t i = 0; i + what.size() <= p.n; ++i) if (std::equal(what.begin(), what.end(), p.w + i)) return true;
        return false;
    };
    CHECK(has(plan.setUp[0], {1, 0x4018, 3, 0x0800100e, 4, 2, 0x0800100f, 4, 1, 0x08001010, 4, 2}));
    CHECK(has(plan.setUp[0], {0x08001012, 4, 4}) && has(plan.setUp[0], {0x07001024, 0x6182}) && has(plan.setUp[0], {0x6182, 1, 0x08001015, 8, 0, 1}));
    CHECK(has(plan.setUp[1], {0x6182, 0x08001063, 16, 0, 3, 1, 3, 0}) && has(plan.setUp[1], {0x08001017, 16, 0, 48000, 16 | 2 << 16, 1, 0}));
    CHECK(has(plan.setUp[2], {3, 0x6182, 1, 0x6032, 2, 0x6032, 1, 0x6033, 2, 0x6033, 1, 0x6034, 2}));
    CHECK(has(plan.setUp[3], {0x6032, 0x08001008}) && has(plan.setUp[3], {0x6033, 0x08001008}));

    static Laptop l;
    l.run(100);
    CHECK(l.recorder.graph().step == G::kUp && !l.starts && !l.recorder.busy() && !l.bus.hears() && !l.recorder.recording);
    CHECK(!(l.bus.reg(a14::kVoice, 0x84) & 1));
    for (uint32_t turn = 1; turn <= 3; ++turn) {
        l.recorder.wanted = 1;
        l.run(60);
        CHECK(l.recorder.recording && l.starts == turn && !l.deafStarts && l.bus.hears());
        CHECK((l.bus.reg(a14::kPins, 0x6000) & 0x3ff) == 0x2c4 && (l.bus.reg(a14::kPins, 0x7000) & 0x3ff) == 0xc4 && l.bus.reg(a14::kPins, 0x6004) == 2);
        l.recorder.ring.clear();
        l.heard.clear();
        l.missed = 0;
        l.macTakes = true;
        l.run(3000);
        // Every frame, in order, and none of what a short piece leaves as it was.
        CHECK(l.missed < 8 && l.heard.size() > 130000 && !l.recorder.ring.dropped);
        for (size_t i = 1; i < l.heard.size(); ++i) CHECK(l.heard[i] == ((l.heard[i - 1] + 1) & 0xffff));
        l.macTakes = false;
        l.recorder.wanted = 0;
        l.run(50);
        CHECK(!l.recorder.recording && l.stops == turn && !l.recorder.busy() && !(l.bus.reg(a14::kVoice, 0x84) & 1) && (l.bus.reg(a14::kVoice, 0x400) & 0x30) == 0x10);
    }
    // The speakers' start leaves a running clock alone.
    l.bus.reg(a14::kVoice, 4) = 1 | 0x100;
    a14::Speakers<Bus> speakers(l.bus);
    CHECK(speakers.open() && l.bus.reg(a14::kVoice, 4) == (1 | 0x100));

    // It ends when the processor falls silent, refuses, or says nonsense.
    for (int way = 0; way < 3; ++way) {
        Laptop bad;
        bad.recorder.wanted = 1;
        bad.run(100);
        CHECK(bad.recorder.recording);
        if (way == 0) bad.dead = true;
        if (way == 1) bad.refuses = true;
        if (way == 2) bad.bytesOff = 64;
        bad.run(2100);
        CHECK(bad.recorder.broken && !bad.recorder.recording && !(bad.bus.reg(a14::kVoice, 0x84) & 1));
    }

    // The headset's way shares nothing with the built-in ones.
    const a14::SoundPlan &ear = a14::sound::kRecordEar;
    for (uint32_t i = 0; i < ear.setUps; ++i) for (uint32_t w : {0x4004, 0x4018, 0x6032, 0x6033, 0x6034, 0x6182}) CHECK(!has(ear.setUp[i], {w}));
    CHECK(has(ear.setUp[1], {0x6192, 0x08001063, 16, 0, 1, 4, 3, 0}) && has(ear.setUp[2], {3, 0x6192, 1, 0x6022, 2, 0x6022, 1, 0x6023, 2, 0x6023, 1, 0x6024, 2}));

    // A headset goes in and out while macOS records, then headphones without a microphone.
    static Laptop h;
    static a14::Headphones<Bus> jack(h.bus);
    CHECK(jack.open());
    h.recorder.jack = &jack;
    h.bus.needsSupply = true;
    h.recorder.wanted = 1;
    h.run(500);
    CHECK(h.recorder.recording && h.bus.hears());
    for (uint32_t i = 0; i < 3; ++i) {
        h.bus.inJack = h.bus.headset = true;
        h.run(1500);
        CHECK(h.recorder.recording && h.bus.micHeard() && !(h.bus.reg(a14::kVoice, 0x84) & 1));
        h.bus.inJack = false;
        h.run(500);
        CHECK(h.recorder.recording && h.bus.hears() && !(h.bus.chip[0x3023] & 0xc0));
    }
    CHECK(h.starts == 7 && h.stops == 6);
    h.bus.headset = false;
    h.bus.inJack = true;
    h.run(1500);
    CHECK(h.starts == 7 && h.bus.hears() && jack.plugged && !jack.mic);
    // The first tenth of a second of a headset is muted, and the plug is gone before that is noticed: a dozen pieces for each turn.
    CHECK(h.wrong <= 3 * 24 && h.right > 500 && !h.recorder.broken && !h.deafStarts);
    // The chip falls silent: the built-in ones take over, and stay.
    h.bus.inJack = false;
    h.run(500);
    h.bus.inJack = h.bus.headset = true;
    h.recorder.wanted = 0;
    h.run(1500);
    CHECK(!h.recorder.recording && jack.mic);
    CHECK(!(h.bus.chip[0x3022] & 0xc0));
    h.bus.deafChip = true;
    h.bus.needsSupply = false;
    h.recorder.wanted = 1;
    h.run(100);
    CHECK(h.recorder.recording && h.bus.hears() && !h.recorder.broken);

    const int16_t wire[] = {0, 32767, -32768};
    float sound[3];
    fromWire(sound, wire, 3, false);
    CHECK(sound[0] == 0 && sound[1] < 1 && sound[1] > 0.999f && sound[2] == -1);
    fromWire(sound, wire, 3, true);
    CHECK(!sound[1] && !sound[2]);
    std::puts("A14 sound recorder PASS");
}
