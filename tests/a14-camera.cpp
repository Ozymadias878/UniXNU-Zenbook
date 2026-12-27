// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-camera: the clocks against a model of the clock controller that objects to a wrong order and to any use of a PLL;
// the control bus against a model of its queues with a sensor behind it; and the rule that the sensor never has power without its light.
//   g++ -std=c++20 -fsanitize=address,undefined -I package/a14-camera tests/a14-camera.cpp -o /tmp/a14-camera && /tmp/a14-camera
#include "A14CamClock.h"
#include "A14CamPower.h"
#include "A14Cci.h"
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

// ---- The clock controllers, by Linux gcc-x1e80100.c and camcc-x1e80100.c ----

struct MainClocks {
    std::map<uint32_t, uint32_t> regs{{0x26004, 0x80000000}, {0x26028, 0x80000000}};
    uint32_t read(uint32_t reg) { CHECK(regs.count(reg)); return regs[reg]; }
    void write(uint32_t reg, uint32_t value) { CHECK(regs.count(reg)); regs[reg] = value & 1; }     // on at once
    void delay(unsigned) {}
};

struct CameraClocks {
    using C = a14::CamClock<MainClocks, CameraClocks>;
    MainClocks &main;
    // What the firmware may leave: sources on PLLs that are off, the sensor's clock with its fraction counter.
    std::map<uint32_t, uint32_t> config{{C::SlowAhbSource, 5u << 8 | 14}, {C::AxiSource, 2u << 8 | 3}, {C::Cci1Source, 2u << 8 | 31},
                                        {C::Mclk4Source, 2u << 12 | 1u << 8 | 19}};
    std::map<uint32_t, uint32_t> live = config, pending;          // the configuration in use
    std::map<uint32_t, uint32_t> sourceOf{{C::CpasAhb, C::SlowAhbSource}, {C::Axi, C::AxiSource}, {C::Cci1, C::Cci1Source}, {C::Mclk4, C::Mclk4Source}};
    std::map<uint32_t, bool> asked;
    uint32_t domain = 1u << 31 >> 31 | 0x8u << 16 | 1u << 1;     // collapsed, hardware control left on, other waits
    bool domainOn = false, stuckDomain = false, stuckSource = false, dead = false;
    unsigned writes = 0;

    bool reachable() { return !dead && (main.regs[0x26004] & 1); }
    bool runs(uint32_t branch) { return domainOn && asked[branch] && (live[sourceOf[branch]] & 0x371f) == 0; }
    uint32_t read(uint32_t reg) {
        if (!reachable()) return ~0u;
        if (reg == C::TitanTop) return domain | (domainOn ? 1u << 31 : 0);
        if (reg == C::TitanTop + 4) return domainOn ? 1u << 16 : 1u << 15;
        if (sourceOf.count(reg)) return (asked[reg] ? 1u : 0) | (runs(reg) ? 0 : 1u << 31);
        for (auto &[rcg, value] : config) {
            if (reg == rcg) return pending.count(rcg) ? 1 : 0;
            if (reg == rcg + 4) return value;
        }
        CHECK(!"read of a register that the driver has no business with");
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK(reachable());
        ++writes;
        if (reg == C::TitanTop) {
            CHECK(!(value & 6) && (value >> 12 & 0xfff) == 0x22f);      // by registers, Linux's waits
            domain = value & ~(1u << 31);
            if (!stuckDomain) domainOn = !(value & 1);
            if (!domainOn) for (auto &[branch, on] : asked) CHECK(!on);  // no clock left on in a domain that goes off
            return;
        }
        if (sourceOf.count(reg)) {
            CHECK(!(value & ~1u & ~(1u << 31)));
            if (value & 1) CHECK(domainOn && (config[sourceOf[reg]] & 0x371f) == 0);   // only from the crystal, only with the domain on
            asked[reg] = value & 1;
            return;
        }
        for (auto &[rcg, current] : config) {
            if (reg == rcg + 4) { CHECK(domainOn); current = value; return; }
            if (reg == rcg) {
                CHECK(domainOn && (value & 1));
                if (stuckSource) pending[rcg] = 1;
                else live[rcg] = current;
                return;
            }
        }
        CHECK(!"write to a register that the driver has no business with (a PLL?)");
    }
    void delay(unsigned) {}
};

static void testClocks()
{
    {
        MainClocks main;
        CameraClocks cc{main};
        a14::CamClock<MainClocks, CameraClocks> clock{main, cc};
        CHECK(clock.on() == 0);
        CHECK(cc.domainOn && (cc.domain & 1u << 11) && cc.runs(clock.Axi) && cc.runs(clock.CpasAhb) && cc.runs(clock.Cci1) && !cc.runs(clock.Mclk4));
        CHECK(clock.sensorClock(true) && cc.runs(clock.Mclk4) && cc.live[clock.Mclk4Source] == 0);
        CHECK(clock.sensorClock(false) && !cc.runs(clock.Mclk4));
        CHECK(clock.sensorClock(true));
        clock.off();                    // with the sensor's clock still on
        CHECK(!cc.domainOn);
        for (auto &[branch, on] : cc.asked) CHECK(!on);
        // A second round finds the sources where it left them, and writes nothing to them.
        const unsigned before = cc.writes;
        CHECK(clock.on() == 0 && cc.writes == before + 6);
        clock.off();
    }
    {   // No answer from the controller: nothing is written to it.
        MainClocks main;
        CameraClocks cc{main};
        cc.dead = true;
        a14::CamClock<MainClocks, CameraClocks> clock{main, cc};
        CHECK(clock.on() == 1);
        clock.off();
        CHECK(!cc.writes);
    }
    {   // The domain does not come up: no clock is asked for.
        MainClocks main;
        CameraClocks cc{main};
        cc.stuckDomain = true;
        a14::CamClock<MainClocks, CameraClocks> clock{main, cc};
        CHECK(clock.on() == 2);
        clock.off();
        for (auto &[branch, on] : cc.asked) CHECK(!on);
    }
    {   // A source that does not take the crystal: its clock is not switched on.
        MainClocks main;
        CameraClocks cc{main};
        cc.stuckSource = true;
        a14::CamClock<MainClocks, CameraClocks> clock{main, cc};
        CHECK(clock.on() == 3);
        CHECK(!clock.sensorClock(true) && !cc.asked[clock.Mclk4]);
        clock.off();
        CHECK(!cc.domainOn);
    }
}

// ---- The sensor's power and the light ----

struct Laptop {
    bool light = false, lightBroken = false, clockOn = false, supplies[2] = {}, held = true;
    int failAt = -1;        // 0 clock, 1 and 2 the supplies
    uint64_t now = 0, releasedAt = 0, supplyAt = 0;
    std::vector<std::string> steps;
    bool powered() const { return clockOn || supplies[0] || supplies[1] || !held; }
    // The rule itself, checked after every step.
    void rule() const { CHECK(!powered() || light); }
    void say(const char *what, bool on) { steps.push_back(std::string(what) + (on ? " on" : " off")); rule(); }
    void lightSet(bool on) { light = on && !lightBroken; say("light", on); }
    bool lightIsOn() const { return light; }
    bool supply(unsigned which, bool on) {
        if (on && failAt == int(1 + which)) return false;
        supplies[which] = on;
        if (on) supplyAt = now;
        say(which ? "2.8 V" : "1.8 V", on);
        return true;
    }
    bool clock(bool on) {
        if (on && failAt == 0) return false;
        clockOn = on;
        say("clock", on);
        return true;
    }
    void reset(bool hold) {
        if (!hold) { CHECK(clockOn && supplies[0] && supplies[1] && now - supplyAt >= 2); releasedAt = now; }
        held = hold;
        say("reset", !hold);
    }
    void sleep(unsigned ms) { now += ms; }
    bool sensorAnswers() const { return clockOn && supplies[0] && supplies[1] && !held && now - releasedAt >= 5; }
};
struct Board {
    Laptop &laptop;
    void light(bool on) { laptop.lightSet(on); }
    bool lightIsOn() { return laptop.lightIsOn(); }
    bool supply(unsigned which, bool on) { return laptop.supply(which, on); }
    bool clock(bool on) { return laptop.clock(on); }
    void reset(bool held) { laptop.reset(held); }
    void sleep(unsigned ms) { laptop.sleep(ms); }
};

static void testPower()
{
    {
        Laptop laptop;
        Board board{laptop};
        a14::CamPower<Board> power{board};
        CHECK(power.on() == 0 && laptop.sensorAnswers() && laptop.light);
        CHECK(laptop.steps.front() == "light on");
        CHECK(power.on() == 0);
        power.off();
        CHECK(!laptop.powered() && !laptop.light && laptop.steps.back() == "light off");
        CHECK(power.on() == 0 && laptop.sensorAnswers());
        power.off();
    }
    // A light that does not come on: the sensor gets nothing.
    {
        Laptop laptop;
        laptop.lightBroken = true;
        Board board{laptop};
        a14::CamPower<Board> power{board};
        CHECK(power.on() == 1 && !laptop.powered());
        for (const std::string &step : laptop.steps) CHECK(step.find(" on") == std::string::npos || step == "light on");
    }
    // Each step that can fail: everything is off afterwards, the light last.
    for (int failAt = 0; failAt < 3; ++failAt) {
        Laptop laptop;
        laptop.failAt = failAt;
        Board board{laptop};
        a14::CamPower<Board> power{board};
        CHECK(power.on() == 2 + failAt);
        CHECK(!laptop.powered() && !laptop.light && !power.powered && laptop.steps.back() == "light off");
    }
}

// ---- The control bus, by Linux i2c-qcom-cci.c, with the sensor on its second bus ----

struct Bus {
    using C = a14::Cci<Bus>;
    Laptop *laptop = nullptr;
    std::deque<uint32_t> queues[2][2], readBuffer[2];
    uint32_t exec[2][2] = {}, status = 0, toClear = 0, mask = 0, timing[2][5] = {};
    std::map<uint16_t, uint8_t> sensor{{0x300a, 0x56}, {0x300b, 0x02}, {0x0100, 0x00}};
    uint16_t pointer = 0;
    bool dead = false, silent = false, halted[2] = {};
    unsigned resets = 0, nacks = 0;

    bool present(unsigned m, uint8_t address) { return m == 1 && address == 0x36 && laptop && laptop->sensorAnswers(); }
    void run(unsigned m, unsigned q) {
        CHECK(!halted[m] && exec[m][q] == queues[m][q].size() && !queues[m][q].empty());
        for (unsigned i = 0; i < 5; ++i) CHECK(i == 3 ? timing[m][i] : timing[m][i] != 0);     // set after the last reset
        if (silent) return;
        std::vector<uint8_t> bytes;
        for (uint32_t word : queues[m][q]) for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(word >> (8 * i)));
        uint8_t address = 0xff;
        for (size_t at = 0; at < bytes.size();) {
            const unsigned command = bytes[at] & 0xf, count = bytes[at] >> 4;
            if (command == C::SetParam) { address = uint8_t((bytes[at] >> 4 | bytes[at + 1] << 4) & 0x7f); at += 4; }
            else if (command == C::Report) { CHECK(bytes[at + 1] & 1); status |= C::report(m, q); at += 4; }
            else if (command == C::Write) {
                CHECK(q == 0 && count >= 1 && count <= 11);
                if (!present(m, address)) { ++nacks; status |= 1u << (27 + 2 * m + q); return; }      // the queue keeps its words
                CHECK(count >= 2);
                pointer = uint16_t(bytes[at + 1] << 8 | bytes[at + 2]);
                for (unsigned i = 2; i < count; ++i) sensor[pointer++] = bytes[at + 1 + i];
                at += (1 + count + 3) & ~3u;
            } else if (command == C::Read) {
                CHECK(q == 1 && count >= 1 && count <= 12);
                if (!present(m, address)) { ++nacks; status |= 1u << (27 + 2 * m + q); return; }
                std::vector<uint8_t> out{uint8_t(address << 1 | 1)};
                for (unsigned i = 0; i < count; ++i) out.push_back(sensor[pointer++]);
                while (out.size() % 4) out.push_back(0xee);
                for (size_t i = 0; i < out.size(); i += 4) readBuffer[m].push_back(out[i] | out[i + 1] << 8 | out[i + 2] << 16 | uint32_t(out[i + 3]) << 24);
                status |= C::done(m, 1);
                at += 4;
            } else CHECK(!"an unknown command in a queue");
        }
        queues[m][q].clear();
    }
    uint32_t read(uint32_t reg) {
        if (dead) return ~0u;
        if (reg == C::HwVersion) return 0x10060000;
        if (reg == C::IrqStatus) return status & mask;
        for (unsigned m = 0; m < 2; ++m) {
            if (reg == C::readLevel(m)) return uint32_t(readBuffer[m].size());
            if (reg == C::readData(m)) { CHECK(!readBuffer[m].empty()); const uint32_t v = readBuffer[m].front(); readBuffer[m].pop_front(); return v; }
            for (unsigned q = 0; q < 2; ++q) if (reg == C::queue(m, q, 1)) return uint32_t(queues[m][q].size());
        }
        CHECK(!"read of an unknown bus register");
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK(!dead);
        if (reg == C::IrqMask) { mask = value; return; }
        if (reg == C::IrqClear) { toClear |= value; return; }
        if (reg == C::IrqGlobalClear) { CHECK(value == 1); status &= ~toClear; toClear = 0; return; }
        if (reg == C::ResetCmd) {
            ++resets;
            for (unsigned m = 0; m < 2; ++m) {
                if (value != C::ResetAll && value != C::resetOf(m)) continue;
                CHECK(value == C::ResetAll || halted[m]);
                halted[m] = false;
                readBuffer[m].clear();
                for (unsigned q = 0; q < 2; ++q) queues[m][q].clear();
                if (value == C::ResetAll) for (uint32_t &t : timing[m]) t = 0;
            }
            CHECK(value == C::ResetAll || value == C::resetOf(0) || value == C::resetOf(1));
            status |= C::ResetDone;
            return;
        }
        if (reg == C::HaltReq) { CHECK(value == 1 || value == 2); halted[value - 1] = true; status |= C::haltAck(value - 1); return; }
        if (reg == C::QueueStart) {
            for (unsigned b = 0; b < 4; ++b) if (value & 1u << b) run(b / 2, b % 2);
            CHECK(value && !(value & ~0xfu));
            return;
        }
        for (unsigned m = 0; m < 2; ++m) {
            for (unsigned n = 0; n < 5; ++n) if (reg == C::ctl(m, n)) { timing[m][n] = value; return; }
            for (unsigned q = 0; q < 2; ++q) {
                if (reg == C::queue(m, q, 0)) { exec[m][q] = value; return; }
                if (reg == C::queue(m, q, 4)) { CHECK(queues[m][q].size() < C::kQueueSize[q]); queues[m][q].push_back(value); return; }
            }
        }
        CHECK(!"write to an unknown bus register");
    }
    void sleep(unsigned ms) { if (laptop) laptop->sleep(ms); }
};

static void testBus()
{
    Laptop laptop;
    Board board{laptop};
    a14::CamPower<Board> power{board};
    Bus io;
    io.laptop = &laptop;
    a14::Cci<Bus> bus{io};
    uint8_t id[2] = {};
    CHECK(bus.start(1) && io.resets == 1);

    // Without power the sensor does not acknowledge, and the bus recovers.
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == bus.NoAnswer && io.nacks == 1 && !io.halted[1] && io.queues[1][0].empty());
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == bus.NoAnswer && io.nacks == 2);

    CHECK(power.on() == 0);
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == 0 && id[0] == 0x56 && id[1] == 0x02);
    CHECK(bus.readRegister(1, 0x35, 0x300a, id, 2) == bus.NoAnswer);                    // nobody at another address
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == 0 && id[0] == 0x56 && id[1] == 0x02);
    // Every length that the controller takes, and none beyond.
    for (unsigned i = 0; i < 16; ++i) io.sensor[uint16_t(0x4000 + i)] = uint8_t(0xa0 + i);
    for (unsigned count = 1; count <= 12; ++count) {
        uint8_t bytes[12] = {};
        CHECK(bus.readRegister(1, 0x36, 0x4000, bytes, count) == 0);
        for (unsigned i = 0; i < count; ++i) CHECK(bytes[i] == 0xa0 + i);
        CHECK(io.readBuffer[1].empty());
    }
    for (unsigned count = 3; count <= 11; ++count) {
        uint8_t bytes[11] = {0x50, 0x00};
        for (unsigned i = 2; i < count; ++i) bytes[i] = uint8_t(count * 16 + i);
        CHECK(bus.write(1, 0x36, bytes, count) == 0);
        for (unsigned i = 2; i < count; ++i) CHECK(io.sensor[uint16_t(0x5000 + i - 2)] == count * 16 + i);
    }
    CHECK(bus.read(1, 0x36, id, 13) == bus.Invalid && bus.read(1, 0x36, id, 0) == bus.Invalid && bus.write(1, 0x36, id, 12) == bus.Invalid &&
          bus.read(2, 0x36, id, 1) == bus.Invalid);
    // Words left in a queue are run off before the next command.
    io.queues[1][1].push_back(bus.SetParam | 0x36u << 4);
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == 0 && id[0] == 0x56);
    // A controller that says nothing: a timeout, then a full reset, and it works again.
    io.silent = true;
    const unsigned resets = io.resets;
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == bus.TimedOut && io.resets > resets);
    io.silent = false;
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == 0 && id[1] == 0x02);
    // The stream control was never written: the sensor was never told to make pictures.
    CHECK(io.sensor[0x0100] == 0);
    power.off();
    CHECK(bus.readRegister(1, 0x36, 0x300a, id, 2) == bus.NoAnswer);

    Bus gone;
    gone.dead = true;
    a14::Cci<Bus> none{gone};
    CHECK(!none.start(1));
}

int main()
{
    testClocks();
    testPower();
    testBus();
    std::puts("a14-camera PASS");
    return 0;
}
