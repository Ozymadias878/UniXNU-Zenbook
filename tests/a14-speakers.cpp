// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-speakers.cpp && ./a.out
#include "a14-speakers-fake.h"
#include <cstdio>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main()
{
    static Fake f;
    f.reg(a14::kPins, 0xa000) = 0x203;  // what someone left there
    f.reg(a14::kSlew, 0xa000) = 0xffffffff;
    a14::Speakers<Fake> s(f);
    CHECK(s.open() && !f.early && !f.outside && s.wire.version == 0x02000000);
    CHECK(f.reg(a14::kPins, 0xa000) == 8 && f.reg(a14::kPins, 0xb000) == 0xa && f.reg(a14::kSlew, 0xa000) == 0xfff5ffff);
    // The amplifiers stay in reset until on(), and go back there with off().
    CHECK(f.reg(a14::kPins, 0xc000) == 0x3c0 && f.reg(a14::kPins, 0xc004) == 0 && !s.wire.present());
    CHECK(f.reg(a14::kWire, 0x101c) == 0xf && f.reg(a14::kWire, 0x1048) == 0x1fu << 17 && f.reg(a14::kWire, 0x314) == 0x80000007);
    CHECK(s.wire.get(1, 0x3401) == -1);
    s.on();
    CHECK(s.wire.present() == 0x14);
    for (uint32_t i = 0; i < 40; ++i) CHECK(s.wire.get(1 + i % 2, 0x3401 + i) == int(((0x3401 + i) ^ (1 + i % 2)) & 0xff));
    f.stale = 2;
    CHECK(s.wire.get(2, 0x3880) == 0x82 && !f.stale);
    f.stale = 3;
    CHECK(s.wire.get(2, 0x3880) == -1);
    s.off();
    CHECK(s.wire.get(1, 0x3401) == -1);
    // Coming back takes a new start of the bus: the old numbers are only for show.
    CHECK(s.wake() && s.wire.get(1, 0x3401) == -1 && s.ready() && s.wire.starts == 2 && s.wire.get(1, 0x3401) >= 0);

    // Either one can be found first.
    for (uint32_t left = 1; left <= 2; ++left) {
        Fake g;
        g.left = left;
        a14::Speakers<Fake> t(g);
        CHECK(t.open() && t.wake() && t.place(0) == left && t.place(1) == 3 - left);
        CHECK(t.play(-9) && !g.loudEarly && !g.outside && !g.early && g.set == 1);
        for (uint32_t i = 0; i < 2; ++i) {
            const uint32_t *amp = g.amps[t.place(i)], far = 0x80 * i;
            CHECK(amp[0x3430] == 1 && amp[0x34b1] == 0x33 && amp[0x348b] == 1 && amp[0x3504] == 0x1d && amp[0x34b0] == 0xf0 && amp[0x34ef] == 0xec);
            // The streams of the left one start a column before those of the right one, in the amplifier and in the controller.
            CHECK(amp[0x130] == 1 && amp[0x132] == 7 && amp[0x134] == 1 + i && amp[0x230] == 15 && amp[0x234] == 3 + i && amp[0x330] == 3);
            CHECK(g.reg(a14::kWire, 0x1164 + 0x300 * i) == (0x01ff0007 | (1 + i) << 8));
            CHECK((g.reg(a14::kSpeaker, 0x400 + far) & 0x3f) == 0x24 && g.reg(a14::kSpeaker, 0x414 + far) == 0xf7);
            CHECK(g.reg(a14::kSpeaker, 0x100 + 8 * i) == 1 + i && (g.reg(a14::kSpeaker, 0x500 + 0x40 * i) & 0x10));
        }
        // Never louder than Linux.
        t.volume(0);
        CHECK(g.reg(a14::kSpeaker, 0x414) == 0xfd && g.reg(a14::kSpeaker, 0x494) == 0xfd);
        t.volume(-200);
        CHECK(g.reg(a14::kSpeaker, 0x414) == 0xac);
        int is[5];
        t.how(0, is);
        CHECK(is[0] == 0x0b && is[1] >= 0);
        t.stop();
        CHECK(g.awake() && !g.set && !g.amps[1][0x3430] && !g.amps[2][0x3430] && g.amps[1][0x120] == 0);
        CHECK((g.reg(a14::kSpeaker, 0x400) & 0x30) == 0x10 && (g.reg(a14::kSpeaker, 0x480) & 0x30) == 0x10);
        CHECK(t.ready() && t.wire.starts == 1 && t.play(-9) && g.set == 1 && g.amps[1][0x3430] && !g.ignored);  // and again
    }
    // A bus that never changes over keeps them silent.
    Fake deaf;
    deaf.switches = false;
    a14::Speakers<Fake> quiet(deaf);
    CHECK(quiet.open() && quiet.wake() && !quiet.play(-9) && !deaf.amps[1][0x3430] && !deaf.amps[2][0x3430]);

    // As qcom.c puts the bytes together: 20 02 17 02, 04 00.
    f.regs.clear();
    struct Numbers { uint32_t read(uint32_t, uint32_t r) { return r == 0x540 ? 0x02170221 : r == 0x544 ? 0x0004 : 0; }
                     void write(uint32_t, uint32_t, uint32_t) {} void sleepUs(uint32_t) {} } numbers;
    CHECK(a14::Speakers<Numbers>(numbers).wire.identity(2) == 0x210217020400);

    CHECK(!a14::Speakers<Numbers>(numbers).wake());

    // A dead bus ends the wait.
    Fake dead;
    dead.busWorks = false;
    a14::Speakers<Fake> none(dead);
    CHECK(!none.open() && !none.ready() && dead.us < 1000000 && none.wire.get(1, 0x3401) == -1);
    std::puts("A14 speakers PASS");
}
