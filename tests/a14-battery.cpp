// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-battery.cpp && ./a.out
#include "A14Battery.h"
#include "QcomGlink.c"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
using Words = std::vector<uint32_t>;
using a14::BatteryTalk, a14::BatteryReading, a14::LowBattery;

static std::vector<uint8_t> bytes(const Words &w)
{
    std::vector<uint8_t> b(4 * w.size());
    std::memcpy(b.data(), w.data(), b.size());
    return b;
}
// As Linux's qcom_battmgr_message has them.
static std::vector<uint8_t> info(uint32_t unit, uint32_t design, uint32_t full, uint32_t millivolts, uint32_t cycles, const char *model, bool counted)
{
    auto b = bytes({32778, 1, 9, unit, design, full, 1, millivolts, 500, 1000, cycles});
    b.resize(12 + 724 + 4);
    std::strcpy(reinterpret_cast<char *>(b.data()) + 12 + 68 + counted, model);
    if (counted) b[12 + 68] = uint8_t(std::strlen(model));
    std::strcpy(reinterpret_cast<char *>(b.data()) + 12 + 196, "SERIAL");
    return b;
}
static std::vector<uint8_t> status(uint32_t state, uint32_t left, uint32_t rate, uint32_t power, uint32_t source)
{
    return bytes({32778, 1, 1, state, left, rate, 15500, power, source, 2987});
}
static bool take(BatteryTalk &t, uint32_t now, const std::vector<uint8_t> &b) { return t.answer(now, b.data(), uint32_t(b.size())); }

// Both ends over the same memory, with the other end's channel opened by itself, as the audio processor does.
struct Dsp { std::vector<Words> got; };
static void state(void *, QcomGlinkChannel *, int) {}
static void ask(void *dsp, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    Words w(length / 4);
    std::memcpy(w.data(), data, 4 * w.size());
    static_cast<Dsp *>(dsp)->got.push_back(w);
}
struct Us { BatteryTalk talk; uint32_t now = 0, readings = 0; };
static void hear(void *us, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    auto *u = static_cast<Us *>(us);
    u->readings += u->talk.answer(u->now, data, length);
}

int main()
{
    uint32_t q[BatteryTalk::kMost];
    // The order of the questions, and what they say.
    BatteryTalk t;
    CHECK(t.next(0, q) == 7 && q[0] == 32778 && q[1] == 2 && q[2] == 4 && !q[3] && !q[6]);
    CHECK(!t.next(100, q) && !take(t, 100, bytes({32778, 2, 4, 0})));
    CHECK(t.next(400, q) == 4 && q[1] == 1 && q[2] == 9 && !q[3]);
    CHECK(!take(t, 410, info(0, 70000, 68000, 15480, 23, "UX3407", false)) && !std::strcmp(t.model, "UX3407"));
    CHECK(t.next(800, q) == 4 && q[2] == 1);
    // On battery: 51 Wh of 68 left, 6.2 W.
    CHECK(take(t, 810, status(1, 51000, 6200, 2, 0)));
    BatteryReading r = t.reading;
    CHECK(r.percent == 75 && !r.external && !r.charging && r.discharging && !r.full && r.millivolts == 15500 && r.milliamps == -400);
    CHECK(r.centidegrees == 2987 && r.warm && r.cycles == 23 && r.health == 97 && r.designMah == 4521 && r.fullMah == 4392 && r.nowMah == 3294);
    CHECK(r.minutes == -1 && r.left == 51000 && r.rate == 6200 && !r.inMah && t.age(1810) == 1000);
    // Nothing more to ask until 30 s have passed; the second reading knows how long it will last.
    CHECK(!t.next(1200, q) && !t.next(30000, q) && t.next(30811, q) == 4 && q[2] == 1 && take(t, 30820, status(1, 50950, 6200, 2, 0)));
    CHECK(t.reading.minutes == 493);
    // The charger is connected: the news lead to a question at once.
    CHECK(!take(t, 31000, bytes({32778, 2, 7, 0x80})) && t.next(31120, q) == 4 && q[2] == 1);
    CHECK(take(t, 31130, status(2, 50950, 45000, 1, 1)));
    CHECK(t.reading.external && t.reading.charging && t.reading.milliamps == 2903 && t.reading.minutes == -1);
    CHECK(!take(t, 31200, bytes({32778, 2, 7, 0x83})) && t.next(31500, q) == 4 && take(t, 31510, status(2, 51000, 45000, 1, 1)));
    CHECK(t.reading.minutes == 22);
    // Full, a charge limit of 80 percent, and a charger that is too weak.
    CHECK(take(t, 31600, status(0, 67900, 0, 1, 1)) && t.reading.full && t.reading.percent == 100 && !t.reading.milliamps && t.reading.minutes == -1);
    CHECK(take(t, 31700, status(0, 54400, 0, 1, 1)) && !t.reading.full && !t.reading.charging && t.reading.external && t.reading.percent == 80);
    CHECK(take(t, 31800, status(1, 54400, 3100, 1, 1)) && t.reading.external && !t.reading.charging && t.reading.milliamps == -200);
    // More in it than it learned to hold; a rate that has a sign; values the firmware does not know.
    CHECK(take(t, 31900, status(0, 69000, 0, 1, 1)) && t.reading.percent == 100);
    CHECK(take(t, 32000, status(1, 34000, uint32_t(-6200), 0, 0)) && t.reading.milliamps == -400 && t.reading.percent == 50);
    CHECK(take(t, 32100, status(1, 34000, 0x80000000, 0, 0)) && !t.reading.milliamps);
    CHECK(take(t, 32150, status(1, 34000, ~0u, 0, 0)));
    CHECK(!take(t, 32200, status(1, ~0u, 100, 0, 0)) && t.reading.percent == 50);
    // The battery's description is asked for again after news about it, and every ten minutes.
    CHECK(!take(t, 33000, bytes({32778, 2, 7, 0x81})) && t.next(33500, q) && q[2] == 9);
    // Others on the same channel, and messages that are too short.
    const uint32_t before = t.answers;
    CHECK(!take(t, 33510, bytes({32779, 1, 9, 1, 2, 3})) && !take(t, 33510, bytes({32778, 1, 9, 0, 1})) && !take(t, 33510, bytes({32778, 1, 1, 0})));
    CHECK(!take(t, 33510, bytes({32778, 1})) && !take(t, 33510, bytes({32778, 2, 7})) && !take(t, 33510, {}) && t.answers == before && t.strange == 2);
    CHECK(!take(t, 33520, info(1, 4500, 4400, 15480, 5, "ASUS", true)) && !std::strcmp(t.model, "ASUS"));
    CHECK(t.next(33900, q) && q[2] == 1 && take(t, 33910, status(1, 2200, 400, 0, 0)));
    CHECK(t.reading.milliamps == -400 && t.reading.nowMah == 2200 && t.reading.designMah == 4500 && t.reading.inMah);

    // A battery that does not know its state yet is asked again.
    BatteryTalk u;
    CHECK(u.next(1, q) && !take(u, 2, bytes({32778, 2, 4, 0})) && u.next(500, q) && !take(u, 510, info(0, 70000, 68000, 15480, 0, "", false)));
    CHECK(u.next(1000, q) && q[2] == 1 && !take(u, 1010, status(0, ~0u, 0, 0, 0)));
    CHECK(!u.next(5000, q) && u.next(11100, q) == 4 && q[2] == 1 && take(u, 11110, status(1, 34000, 6000, 0, 0)) && u.reading.percent == 50);
    // After a sleep both come anew.
    u.refresh();
    CHECK(u.next(12000, q) == 4 && q[2] == 9);

    // Nobody answers: 5 questions 2 s apart, then one in 30 s.
    BatteryTalk silent;
    uint32_t asked = 0, late = 0;
    for (uint32_t now = 1; now < 300000; now += 100) {
        const bool out = silent.next(now, q);
        asked += out;
        late += out && now > 60000;
    }
    CHECK(asked >= 10 && asked <= 16 && late == 8 && silent.lost + 1 >= asked);

    // Almost empty: three readings, a minute's peace after a wake, and never with a charger.
    LowBattery low;
    BatteryReading e = {};
    e.discharging = true;
    e.percent = 3;
    CHECK(!low.step(0, e) && !low.step(1000, e) && !low.step(10000, e) && low.step(20000, e));
    CHECK(!low.step(30000, e) && !low.step(40000, e) && !low.step(50000, e) && !low.step(60000, e) && !low.step(70000, e) && low.step(80000, e));
    CHECK(!low.step(200000, e) && !low.step(210000, e));
    e.external = true;
    CHECK(!low.step(220000, e));
    e.external = false;
    CHECK(!low.step(230000, e) && !low.step(240000, e) && low.step(250000, e));
    e.percent = 4;
    for (uint32_t now = 400000; now < 900000; now += 10000) CHECK(!low.step(now, e));

    // Over the real link code, beside the sound's channel.
    static uint32_t at[8];
    static uint8_t out[16384], in[16384];
    static uint8_t ourRoom[1024 * 16], soundRoom[512 * 20], dspRoom[256 * 4], dspSound[256 * 4];
    QcomGlink ours = {}, theirs = {};
    Us us;
    Dsp dsp, other;
    const QcomGlinkClient ourClient = {state, hear}, theirClient = {state, ask};
    qcom_glink_init(&ours, {at + 1, at, out, sizeof out}, {at + 3, at + 2, in, sizeof in}, nullptr, nullptr);
    qcom_glink_init(&theirs, {at + 3, at + 2, in, sizeof in}, {at + 1, at, out, sizeof out}, nullptr, nullptr);
    CHECK(qcom_glink_channel(&ours, "adsp_apps", 512, 20, soundRoom, &theirClient, &other, 0));
    QcomGlinkChannel *channel = qcom_glink_channel(&ours, "PMIC_RTR_ADSP_APPS", 1024, 16, ourRoom, &ourClient, &us, 0);
    CHECK(qcom_glink_channel(&theirs, "adsp_apps", 256, 4, dspSound, &theirClient, &other, 1));
    QcomGlinkChannel *remote = qcom_glink_channel(&theirs, "PMIC_RTR_ADSP_APPS", 256, 4, dspRoom, &theirClient, &dsp, 1);
    uint32_t words = 0, percent = 90;
    for (; us.now < 200000; us.now += 100) {
        CHECK(qcom_glink_poll(&ours) >= 0 && qcom_glink_poll(&theirs) >= 0);
        for (const Words &w : dsp.got) {
            CHECK(w[0] == 32778);
            const auto reply = w[2] == 9 ? info(0, 70000, 68000, 15480, 23, "UX3407", false) :
                w[2] == 1 ? status(1, 680 * percent--, 6200, 2, 0) : bytes({32778, 2, 4, 0});
            CHECK(qcom_glink_send(&theirs, remote, reply.data(), uint32_t(reply.size())) == QcomGlinkOk);
        }
        dsp.got.clear();
        if (channel->up && !words) words = us.talk.next(us.now, q);
        if (words && qcom_glink_send(&ours, channel, q, 4 * words) != QcomGlinkAgain) words = 0;
    }
    CHECK(us.readings == 7 && us.talk.reading.percent == 84 && !us.talk.lost && !ours.dropped && !theirs.dropped);

    // Damaged messages must not reach outside of the memory (the sanitizers look).
    std::srand(1);
    for (unsigned round = 0; round < 200000; ++round) {
        std::vector<uint8_t> b(size_t(std::rand() % 760));
        for (auto &x : b) x = uint8_t(std::rand());
        if (b.size() >= 12) {
            const uint32_t head[3] = {32778, 1, uint32_t(std::rand() % 10)};
            std::memcpy(b.data(), head, sizeof head);
        }
        (void)take(t, round, b);
        CHECK(t.reading.percent >= 0 && t.reading.percent <= 100 && std::strlen(t.model) < sizeof t.model);
        (void)t.next(round, q);
    }
    std::puts("A14 battery PASS");
}
