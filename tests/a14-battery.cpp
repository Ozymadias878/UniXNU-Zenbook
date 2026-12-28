// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-battery.cpp && ./a.out
#include "A14Battery.h"
#include "A14PortTalk.h"
#include "A14PdChip.h"
#include "A14ChargeLog.h"
#include <string>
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

// The USB-C part of the audio processor: UCSI memory of version 2.1 or 1.2, two ports.
struct Ports {
    uint32_t cci = 0, commands[256] = {}, bad = 0, polls = 0, listens = 0, dones = 0, tells = 0, broken = 0;
    bool old = false, enabled = false;
    Words status[2] = {{0, 0, 0}, {0, 0, 0}}, in = {0, 0, 0};
    std::vector<uint8_t> take(const uint32_t *q, uint32_t size) {
        const uint32_t room = old ? 48 : 528;
        if (q[0] == 32780) {
            bad += size != 24 || q[1] != 1 || q[2] != 0x15 || q[5] || (q[3] == 0x10 ? q[4] != 0 : q[3] != 0x11 || q[4] > 1);
            ++(q[3] == 0x10 ? listens : dones);
            return bytes({32780, 1, 0x15, 0});
        }
        if (q[0] != 32779 || q[1] != 1) return ++bad, bytes({});
        if (q[2] == 0x11) {
            bad += size != 12;
            Words w(3 + room / 4 + 1);
            w[0] = 32779, w[1] = 1, w[2] = 0x11, w[3] = old ? 0x120 : 0x210;
            // The first look finds it busy.
            w[4] = polls++ ? cci : 1u << 28;
            for (int i = 0; i < 3; ++i) w[7 + i] = in[i];
            return bytes(w);
        }
        bad += q[2] != 0x12 || size != 12 + room + 4;
        const uint32_t command = q[5], what = command & 0xff;
        ++commands[what];
        polls = 0;
        cci = 1u << 31;
        if (what == 0x12 && command >> 16 == 2 && broken) {             // one bad answer doesn't end the questions about a port
            --broken;
            cci |= 1u << 30;
            return bytes({32779, 1, 0x12, 0});
        }
        if (what == 5) enabled = true, tells = command >> 16;
        else if (what == 4) cci = 1u << 29;
        else if (what == 0x12 && enabled) {
            const uint32_t n = command >> 16;
            if (n >= 1 && n <= 2) in = status[n - 1];
            else cci |= 1u << 30;
        } else ++bad;
        return bytes({32779, 1, 0x12, 0});
    }
};
static uint32_t run(a14::PortTalk &t, Ports &p, uint32_t &now, uint32_t until, std::vector<uint32_t> &changes)
{
    uint32_t q[a14::PortTalk::kMostBytes / 4], sent = 0;
    for (; now < until; now += 50) {
        const uint32_t size = t.next(now, q);
        if (!size) continue;
        ++sent;
        const auto reply = p.take(q, size);
        if (const uint32_t n = t.answer(reply.data(), uint32_t(reply.size()))) changes.push_back(n);
        // Every command makes news too.
        if (size > 24) (void)t.answer(bytes({32779, 2, 0x13, 0, 0, 0}).data(), 24);
    }
    return sent;
}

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

// An arbiter with two buses: 3 places on the first, then the second with the chips of devices 7 and 10 (both parts), a repeater, and
// device 11, whose power delivery part does not answer and which has no Type-C part.
struct FakeArbiter {
    uint32_t ids[10] = {0x013, 0x015, 0x117, 0x717, 0x715, 0xa17, 0xafd, 0xa15, 0xb17, 0xa17};
    uint8_t reg40[10] = {0, 0, 0, 5, 0, 1, 0, 0, 0, 9}, attached = 0;
    uint32_t asked[10] = {}, reads = 0;
    uint32_t read(uint32_t a) {
        if (a == 0x0c400000) return 7u << 28;
        if (a == 0x0c400004) return 3;
        if (a == 0x0c400008) return 7;
        if (a >= 0x0c402000 && a < 0x0c402028) return ids[(a - 0x0c402000) / 4] << 8;
        if (a >= 0x0c432000 && a < 0x0c43201c) return 4;                               // by place on the second bus
        const uint32_t place = (a - 0x0c440000) / 0x20, what = (a - 0x0c440000) % 0x20, reg = asked[place] >> 4 & 0xff;
        if (what == 8) return place == 8 ? 4 : 1;                                     // device 11: denied
        if (what != 0x18) return 0;
        ++reads;
        return reg == 0x40 ? reg40[place] : reg == 0x0b ? attached : reg;
    }
    void write(uint32_t a, uint32_t v) { asked[(a - 0x0c440000) / 0x20] = v; }
    void delay(uint32_t) {}
};

int main()
{
    {
        using Chips = a14::PdChips<FakeArbiter>;
        FakeArbiter arbiter;
        Chips chips(arbiter);
        CHECK(chips.find() == 3 && chips.device[0] == 7 && chips.device[1] == 10 && chips.device[2] == 11);   // not the first bus's, each once
        CHECK(chips.place[1][0] == 5 && chips.place[1][1] == 7 && chips.has[0][1] && !chips.has[2][1] && chips.owner[1] == 4);
        uint32_t said = 0;
        Chips::Reading seen[3];
        const auto say = [&](uint32_t device, const Chips::Reading &r) { seen[device == 7 ? 0 : device == 10 ? 1 : 2] = r; ++said; };
        chips.look(say);
        CHECK(said == 3 && seen[0].byte[0] == 5 && seen[1].byte[0] == 1 && seen[1].byte[5] == 0x4c && seen[1].byte[6] == 6 && !seen[1].failed);
        CHECK(seen[2].failed == 0x3ff && seen[2].why == 4);                 // all of it, and the Type-C part was never there
        chips.look(say);
        CHECK(said == 3);                                                   // nothing changed
        arbiter.attached = 0x21;                                            // a plug: both chips' Type-C parts say so
        chips.look(say);
        CHECK(said == 5 && seen[1].byte[9] == 0x21);
        const uint32_t reads = arbiter.reads;
        chips.look(say);
        CHECK(arbiter.reads == reads + 20 && chips.failures[2] == 3);       // the chip that never answers is left alone now
        chips.mark();                                                       // a port was announced: everything that is read is printed
        chips.look(say);
        CHECK(said == 7);
        chips.look(say);
        CHECK(said == 7);
        arbiter.reg40[5] = 0;
        chips.look(say);
        CHECK(said == 8 && seen[1].byte[0] == 0 && chips.lines == 8);
    }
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
    // Still awake at 1 percent: three readings and a voltage that fits, and only once. Sleep is asked for as before.
    LowBattery last;
    e.percent = 1;
    e.millivolts = 12400;
    for (uint32_t now = 0; now < 300000; now += 10000) CHECK(last.step(now, e) != LowBattery::ShutDown);
    e.millivolts = 0;
    for (uint32_t now = 300000; now < 600000; now += 10000) CHECK(last.step(now, e) != LowBattery::ShutDown);
    e.millivolts = 10100;
    CHECK(last.step(600000, e) != LowBattery::ShutDown && last.step(610000, e) != LowBattery::ShutDown && last.step(620000, e) == LowBattery::ShutDown);
    for (uint32_t now = 630000; now < 900000; now += 10000) CHECK(last.step(now, e) != LowBattery::ShutDown);
    e.percent = 3;
    last = {};
    for (uint32_t now = 0; now < 300000; now += 10000) CHECK(last.step(now, e) != LowBattery::ShutDown);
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
    // An answer of the log's size takes several looks at the link.
    {
        struct Heard { uint32_t length = 0, sum = 0; } heard;
        static uint8_t logRoom[(a14::ChargeLog::kMostBytes + 52) * 2], dspLog[256 * 4];
        const QcomGlinkClient logClient = {state, [](void *h, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
            static_cast<Heard *>(h)->length = length;
            for (uint32_t i = 0; i < length; ++i) static_cast<Heard *>(h)->sum += data[i];
        }};
        CHECK(qcom_glink_channel(&ours, "PMIC_LOGS_ADSP_APPS", a14::ChargeLog::kMostBytes + 52, 2, logRoom, &logClient, &heard, 0));
        QcomGlinkChannel *far = qcom_glink_channel(&theirs, "PMIC_LOGS_ADSP_APPS", 256, 4, dspLog, &theirClient, &other, 1);
        for (int i = 0; i < 20; ++i) CHECK(qcom_glink_poll(&ours) >= 0 && qcom_glink_poll(&theirs) >= 0);
        const std::vector<uint8_t> big(8000, 1);            // the sender here takes messages up to half of the FIFO
        const int sent = qcom_glink_send(&theirs, far, big.data(), 8000);
        for (int i = 0; i < 20; ++i) CHECK(qcom_glink_poll(&ours) >= 0 && qcom_glink_poll(&theirs) >= 0);
        CHECK(sent == QcomGlinkOk && heard.length == 8000 && heard.sum == 8000);
    }
    CHECK(us.readings == 7 && us.talk.reading.percent == 84 && !us.talk.lost && !ours.dropped && !theirs.dropped);

    // The USB-C ports: only questions, a port that isn't there, a charger that comes, and nothing endless.
    for (const bool old : {false, true}) {
        a14::PortTalk ports;
        Ports p;
        p.old = old;
        p.status[0] = {1u << 19 | 1u << 20 | 1u << 16 | 2u << 29, 0, 0};
        std::vector<uint32_t> changes;
        uint32_t now = 0;
        run(ports, p, now, 20000, changes);
        CHECK((changes == std::vector<uint32_t>{1, 2}) && ports.port[0].gives() && ports.port[0].partner() == 2 && !ports.port[1].connected());
        CHECK(ports.version == (old ? 0x120 : 0x210) && ports.missing[2] && !ports.failed && !ports.lost);
        CHECK(p.listens == 1 && !p.dones);
        // A dock with a screen, as in a14-usb-68: DisplayPort without a screen yet, with one, the plug turned over, the screen off, and unplugged.
        {
            a14::PortTalk dock;
            const auto say = [&](uint32_t vendor, uint32_t port, uint32_t kind, uint32_t pins) {
                (void)dock.answer(bytes({32780, 2, vendor << 16 | 0x16, port, kind, pins, 0, 0}).data(), 32);
                return dock.screen;
            };
            CHECK(!say(0xff00, 0x10001, 0xff000000, 0) && say(0xff01, 0x30001, 0xff012109, 4) == 0x104);
            CHECK(say(0xff01, 0x30001, 0xff012109, 0x44) == 0x244 && say(0xff01, 0x30001, 0xff012109, 0xc4) == 0x344);
            CHECK(say(0xff01, 0x10001, 0xff012109, 0x44) == 0 && say(0xff01, 0x30101, 0xff012109, 0x44) == 0x4c4);
            CHECK(say(0xff01, 0x30100, 0xff012109, 0x44) == 0x4c4);         // the drive's port changes nothing
            CHECK(!say(0xff01, 0x201, 0xff010000, 0) && !say(0xff01, 0x201, 0xff010000, 0x44));
        }
        // Port 1 gets a charger: the lines are news, and each gets one "done".
        (void)ports.answer(bytes({32780, 2, 0x413c0016, 0x00000001, 0, 0, 0, 0}).data(), 32);
        (void)ports.answer(bytes({32780, 2, 0x16, 0x000000ff, 0, 0, 0, 0}).data(), 32);
        p.status[1] = {0x4000 | 1u << 19 | 3u << 16 | 1u << 29, 0x1304b12c, 1};
        (void)ports.answer(bytes({32779, 2, 0x13, 4, 0, 0}).data(), 24);
        run(ports, p, now, 40000, changes);
        CHECK(changes.size() == 3 && changes[2] == 2 && p.dones == 1 && ports.lines == 2 && ports.port[1].connected() && !ports.port[1].gives() && ports.port[1].mode() == 3);
        CHECK(ports.port[1].request() == 0x1304b12c && ports.port[1].charging() == 1);
        const uint32_t sent = run(ports, p, now, 340000, changes);
        CHECK(changes.size() == 3 && sent < 400 && !p.bad && !p.commands[1] && p.commands[5] == 1 && p.commands[0x12]);
        for (uint32_t i = 0; i < 256; ++i) CHECK(i == 4 || i == 5 || i == 0x12 || !p.commands[i]);
        ports.restart();
        run(ports, p, now, 345000, changes);
        CHECK(p.commands[5] == 2 && p.tells == 0x5007 && !ports.videoAsked());
        // A dock in place of the charger, after one answer that failed: the talk about video is asked for once, and again after a restart.
        p.broken = 1;
        p.status[1] = {0x4000 | 1u << 19 | 1u << 20 | 3u << 16 | 2u << 29, 0, 0};
        run(ports, p, now, 420000, changes);
        CHECK(!p.broken && ports.port[1].gives() && ports.videoAsked() && p.commands[5] == 3 && p.tells == 0x5807 && (p.tells & 0x5804) == 0x5804);
        const uint32_t before = p.commands[0x12];
        ports.restart();
        run(ports, p, now, 520000, changes);
        CHECK(p.commands[5] == 4 && p.tells == 0x5807 && p.commands[0x12] > before && !p.bad);
    }
    // A USB device on the port does the same, also before the first question.
    {
        a14::PortTalk ports;
        Ports p;
        std::vector<uint32_t> changes;
        uint32_t now = 0;
        ports.wantVideo();
        run(ports, p, now, 20000, changes);
        CHECK(p.commands[5] == 1 && p.tells == 0x5807 && ports.videoAsked() && !p.bad);
    }
    // Quick answers: for 4 s after a port's message, 75 s at most, and again after a calm time or five minutes.
    {
        a14::PortTalk ports;
        const auto lines = bytes({32780, 2, 0xff000016, 0x10001, 0xff000000, 0, 0, 0}), other = bytes({32782, 2, 0x103, 1}),
                   status = bytes({32778, 2, 7, 0x80}), news = bytes({32779, 2, 0x13, 0x80000000, 0, 0});
        (void)ports.answer(status.data(), 16);
        (void)ports.answer(news.data(), 24);
        CHECK(!ports.quick(100));
        (void)ports.answer(lines.data(), 32);
        CHECK(ports.quick(1000) && ports.quick(4900) && !ports.quick(5000) && !ports.quick(9000));
        (void)ports.answer(other.data(), 16);
        CHECK(ports.quick(20000) && !ports.quick(24000));
        uint32_t quick = 0;
        for (uint32_t now = 50000; now < 950000; now += 100) {
            if (now % 1000 == 0) (void)ports.answer(lines.data(), 32);
            quick += ports.quick(now);
        }
        CHECK(quick == 3 * 750);
        CHECK(!ports.quick(960000));
        (void)ports.answer(lines.data(), 32);
        CHECK(ports.quick(970000));
    }
    // A charger that starts over every 1040 ms: four ways take turns, eight rounds each, and the one that worked comes first the next time.
    // A drive on the first port, and a hub on the second that shows up once, don't count.
    {
        a14::PortTalk ports;
        Ports p;
        std::vector<uint32_t> changes;
        uint32_t now = 0, awake = 0, load = 0, verbose = 0;
        const auto in = bytes({32780, 2, 0xff000016, 0x10001, 0xff000000, 0, 0, 0}), out = bytes({32780, 2, 0xff000016, 0x201, 0xff000000, 0, 0, 0}),
                   drive = bytes({32780, 2, 0xff000016, 0x10100, 0xff000000, 0, 0, 0});
        run(ports, p, now, 10000, changes);
        for (uint32_t i = 0; i < 20; ++i) (void)ports.answer(drive.data(), 32);
        CHECK(ports.quick(now) && !ports.loops && !ports.way() && !ports.looping(now) && !ports.fed());
        CHECK(ports.logs() && !ports.fresh());                              // the log is on while the port is empty
        (void)ports.answer(in.data(), 32);
        CHECK(ports.quick(now) && ports.loops == 1 && ports.looping(now) && !ports.looping(now + 2500) && !ports.awake(now) && !ports.load(now));
        CHECK(ports.logs() && ports.fresh() && !ports.fresh());             // a new charger, said once
        run(ports, p, now, 20000, changes);
        for (uint32_t round = 1; round <= 45; ++round) {
            (void)ports.answer(in.data(), 32);
            (void)ports.quick(now);
            CHECK(ports.loops == round && ports.way() == (round - 1) / 8 % 4);
            CHECK(ports.logs() == (round <= 2 || a14::PortTalk::verbose(ports.way())) && ports.fresh() == (round == 1));   // new again after 10 s
            awake += ports.awake(now + 1000), load += ports.load(now + 1000), verbose += a14::PortTalk::verbose(ports.way());
            run(ports, p, now, now + 1040, changes);
        }
        CHECK(awake == 13 && load == 8 && verbose == 16);
        CHECK(ports.fed() && !ports.fed() && ports.took == 45 && ports.first == 1 && ports.way() == 1 && !ports.looping(now) && !ports.awake(now));
        // Taken out and put in again.
        (void)ports.answer(out.data(), 32);
        (void)ports.quick(now);
        CHECK(!ports.loops && ports.way() == 1 && ports.logs() && !ports.fresh());
        (void)ports.answer(in.data(), 32);
        (void)ports.quick(now);
        CHECK(ports.way() == 1 && ports.awake(now) && ports.logs() && ports.fresh());
        (void)ports.answer(out.data(), 32);
        CHECK(!ports.loops && ports.way() == 1 && !ports.fed());
        run(ports, p, now, now + 10000, changes);
        CHECK(!p.commands[3] && !p.bad && !ports.failed);
    }
    {
        a14::PortTalk ports;
        uint32_t words[a14::PortTalk::kMostBytes / 4], asked = 0;
        for (uint32_t now = 1; now < 300000; now += 100) asked += ports.next(now, words) != 0;
        CHECK(asked == 6);
        for (unsigned round = 0; round < 100000; ++round) {
            if (round % 200 == 0) ports = {};
            (void)ports.next(round * 150, words);
            std::vector<uint8_t> b(size_t(std::rand() % 700));
            for (auto &x : b) x = uint8_t(std::rand());
            if (b.size() >= 12) {
                const uint32_t head[3] = {32779, 1, 0x11u + uint32_t(std::rand() % 3)};
                std::memcpy(b.data(), head, sizeof head);
            }
            CHECK(ports.answer(b.data(), uint32_t(b.size())) <= 3);
        }
    }

    // The charging part's log: lines, one question a second, an end to the text, and another round after a change.
    // The log of a dock: once it is connected and takes power, only the talk about video, for 12 s, also without room for the rest. Not for a charger.
    for (const char *direction : {"1", "0"}) {
        a14::ChargeLog log;
        uint32_t w[8], asked = 0, stamp = 1;
        std::vector<std::string> lines;
        const auto say = [&](const char *line) { lines.push_back(line); };
        const auto hear = [&](const std::string &s) {
            char time[24];
            std::snprintf(time, sizeof time, "0x%016X: ", stamp++);
            auto b = bytes({32778, 1, 0x18});
            const std::string t = time + s;
            b.insert(b.end(), t.begin(), t.end());
            b.push_back(0);
            log.answer(b.data(), uint32_t(b.size()), say);
        };
        CHECK(log.next(0, w, true, false, true) == 8 && log.next(60000, w, true, false, true) == 0 && log.close(60000));
        CHECK(log.next(60000, w, true, false, true) == 4);
        hear(std::string("Info: lpm: ConnectStatus=1:PowerOpMode=4:PowerDirection=") + direction + ":Battery");
        CHECK(log.dock(60001) == (*direction == '1'));
        while (log.printed < a14::ChargeLog::kStartText + a14::ChargeLog::kCloseText) hear(std::string(150, 'x'));
        lines.clear();
        for (uint32_t now = 60040; now < 90000; now += 10) if (log.next(now, w, true, false, true)) {
            ++asked;
            hear("Info: nothing of interest");
            hear("Info: pe: VDM Discover SVIDs");
        }
        if (*direction == '1') CHECK(asked > 250 && asked <= 300 && lines.size() == asked && lines[0].find("VDM") != std::string::npos);
        else CHECK(!asked && lines.empty());
        // Endless talk ends as well.
        for (uint32_t i = 0; i < 40; ++i) {
            const uint32_t now = 100000 + i * 20000;
            log.look(now);
            for (uint32_t j = 0; j < 20000; j += 40) if (log.next(now + j, w, true, false, true)) hear("Info: VDM ConnectStatus=1:PowerDirection=" + std::string(direction) + ":" + std::string(120, 'v'));
        }
        uint32_t text = 0;
        for (const auto &line : lines) text += uint32_t(line.size());
        CHECK(text < a14::ChargeLog::kMostText + a14::ChargeLog::kCloseText + (a14::ChargeLog::kMostDocks + 1) * a14::ChargeLog::kDockText);
    }

    {
        a14::ChargeLog log;
        uint32_t w[8], asked = 0;
        std::vector<std::string> lines;
        const auto say = [&](const char *line) { lines.push_back(line); };
        const auto text = [](const std::string &s, uint32_t size) {
            auto b = bytes({32778, 1, 0x18});
            b.insert(b.end(), s.begin(), s.end());
            b.resize(size);
            return b;
        };
        CHECK(log.next(0, w, true, false, true) == 8 && w[0] == 32778 && w[1] == 1 && w[2] == 0x19 && !w[3] && w[4] == ~0u && w[5] == ~0u && w[6] == 5);
        CHECK(log.next(0, w, true, false, true) == 4 && w[0] == 32778 && w[1] == 1 && w[2] == 0x18 && w[3] == 8192 && !log.next(900, w, true, false, true) && log.next(1100, w, true, false, true) == 4);
        const auto one = text("first\r\n\nsecond\x01 line\n" + std::string(450, 'x') + "\nlast", 8204);
        log.answer(one.data(), 8204, say);
        CHECK(lines.size() == 6 && lines[0] == "first" && lines[1] == "second line" && lines[2].size() == 200 && lines[4].size() == 50 && lines[5] == "last");
        const auto cut = text("ab", 14);
        log.answer(cut.data(), 14, say);
        CHECK(lines.size() == 7 && lines[6] == "ab" && log.answers == 2);
        log.answer(cut.data(), 12, say);
        log.answer(cut.data(), 3, say);
        CHECK(log.odd == 2 && lines.size() == 7);
        const auto full = text(std::string(8192, 'y'), 8204);
        for (uint32_t now = 2200; now < 50000; now += 100) if (log.next(now, w, true, false, true)) { ++asked; log.answer(full.data(), 8204, say); }
        CHECK(asked == 6 && log.printed >= a14::ChargeLog::kStartText);
        log.look(60000);
        for (uint32_t now = 60000; now < 90000; now += 100) if (log.next(now, w, true, false, true)) { ++asked; log.answer(cut.data(), 14, say); }
        CHECK(asked == 14 || asked == 15);
        for (uint32_t round = 0; round < 50; ++round) {
            log.look(100000 + round * 10000);
            for (uint32_t i = 0; i < 9; ++i) if (log.next(100000 + round * 10000 + i * 1000, w, true, false, true)) log.answer(full.data(), 8204, say);
        }
        CHECK(log.printed < a14::ChargeLog::kMostText + 8192 && !log.next(700000, w, true, false, true));
    }

    // The same log closely: 25 questions a second for two rounds of a charger, eight times at most, and no line twice.
    {
        a14::ChargeLog log;
        uint32_t w[8], asked = 0;
        std::vector<std::string> lines;
        const auto say = [&](const char *line) { lines.push_back(line); };
        const auto give = [&](const std::string &s) {
            auto b = bytes({32778, 1, 0x18});
            b.insert(b.end(), s.begin(), s.end());
            log.answer(b.data(), uint32_t(b.size()), say);
        };
        give("0x000000000000000A: a\n0x000000000000000B: b\n more\n");
        give("0x000000000000000A: a\n over\n0x000000000000000B: c\n0x00000000000000fc: d\n0x00000000000000zz: e\n0x1");
        CHECK((lines == std::vector<std::string>{"0x000000000000000A: a", "0x000000000000000B: b", " more", "0x000000000000000B: c",
                                                 "0x00000000000000fc: d", "0x00000000000000zz: e", "0x1"}));
        CHECK(log.next(90000, w, true, false, true) == 8);
        CHECK(!log.closely(100000) && log.close(100000) && log.closely(100000) && log.closely(102199) && !log.closely(102200));
        for (uint32_t now = 100000; now < 120000; now += 5) asked += log.next(now, w, true, false, true) != 0;
        CHECK(asked == 55);
        const std::string much(8000, 'y');
        CHECK(!log.next(102300, w, true, false, true));
        for (uint32_t i = 1; i < a14::ChargeLog::kMostClose; ++i) CHECK(log.close(200000 + 10000 * i));
        CHECK(!log.close(400000));
        // Nothing is asked while it should write nothing. To keep it busy, one question after the other, without printing.
        const auto done = bytes({32778, 1, 0x19, 0});
        CHECK(log.next(300000, w, false, false, true) == 8 && !w[4] && !w[5] && !w[6]);
        log.answer(done.data(), 16, say);
        CHECK(log.sets == 1 && !log.odd && !log.next(300000, w, false, false, true));
        const size_t before = lines.size();
        const uint32_t printed = log.printed;
        CHECK(log.next(300000, w, true, true, false) == 8 && log.next(300003, w, true, true, false) == 4 && !log.next(300006, w, true, true, false));
        give(much);
        CHECK(log.next(300009, w, true, true, false) == 4 && !log.next(300108, w, true, true, false) && log.next(300109, w, true, true, false) == 4);
        CHECK(lines.size() == before && log.printed == printed);
        log.restart();
        CHECK(log.next(400000, w, true, false, false) == 8 && !log.next(400001, w, true, false, false));
    }

    // The A14's own answers in a14-usb-41: no design voltage, and a rate below 0.
    {
        BatteryTalk a14;
        CHECK(!take(a14, 1, info(0, 70016, 63213, 0, 60, "", false)) && take(a14, 2, status(1, 62576, 0xfffff108, 2, 0)));
        CHECK(a14.reading.percent == 99 && a14.reading.rate == -3832 && a14.reading.fullMah == 5444 && a14.reading.nowMah == 5389);
        CHECK(a14.reading.designMah == 6030 && a14.reading.cycles == 60 && a14.reading.health == 90);
    }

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
    {
        // The log gets a port's lines when they change: a charger over and over, a screen, its "plugged in", another port, and nothing else.
        a14::PortTalk ports;
        const auto charger = bytes({32780, 2, 0xff000016, 0x10001, 0xff000000, 0, 0, 0}), screen = bytes({32780, 2, 0xff010016, 0x20001, 0xff010000, 0x04, 0, 0}),
                   plugged = bytes({32780, 2, 0xff010016, 0x20001, 0xff010000, 0x44, 0, 0}), drive = bytes({32780, 2, 0xff000016, 0x10100, 0xff000000, 0, 0, 0}),
                   odd = bytes({32780, 2, 0xff000016, 0x10009, 0, 0, 0, 0}), done = bytes({32780, 1, 0x15, 0});
        const auto differs = [&](const auto &m) { return ports.differs(m.data(), uint32_t(m.size())); };
        CHECK(differs(charger) && !differs(charger) && differs(screen) && differs(plugged) && !differs(plugged));
        CHECK(differs(drive) && !differs(plugged) && !differs(drive) && differs(charger));
        CHECK(!differs(odd) && !differs(done));
    }
    std::puts("A14 battery PASS");
}
