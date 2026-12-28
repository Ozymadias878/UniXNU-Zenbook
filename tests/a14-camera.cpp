// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-camera: the clocks against a model of the clock controller that objects to a wrong order and to a clock on a PLL
// that does not run;
// the control bus against a model of its queues with a sensor behind it; the rule that the sensor never has power without its light; and
// the way of a picture into memory against models of the sensor, the lanes' receiver, the decoder and the writer, with a memory that objects
// to a write outside the buffer.
//   g++ -std=c++20 -fsanitize=address,undefined -I package/a14-camera tests/a14-camera.cpp -o /tmp/a14-camera && /tmp/a14-camera
#include "A14CamCapture.h"
#include "A14CamClock.h"
#include "A14CamColour.h"
#include "A14CamCsid.h"
#include "A14CamExposure.h"
#include "A14CamPhy.h"
#include "A14CamPower.h"
#include "A14CamSensor.h"
#include "A14CamWriter.h"
#include "A14Cci.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

// ---- The clock controllers, by Linux gcc-x1e80100.c and camcc-x1e80100.c ----

struct MainClocks {
    std::map<uint32_t, uint32_t> regs{{0x26004, 0x80000000}, {0x26028, 0x80000000}, {0x26010, 0x80000000}, {0x2601c, 0x80000000}};
    uint32_t read(uint32_t reg) { CHECK(regs.count(reg)); return regs[reg]; }
    void write(uint32_t reg, uint32_t value) { CHECK(regs.count(reg)); regs[reg] = value & 1; }     // on at once
    void delay(unsigned) {}
};

struct CameraClocks {
    using C = a14::CamClock<MainClocks, CameraClocks>;
    struct Pll { uint32_t mode = 0, opmode = 0, l = 0, alpha = 0, user = 0, userHigh = 0, config[3] = {}, test[4] = {}; bool broken = false; };
    MainClocks &main;
    // What the firmware may leave: sources on PLLs that are off, the sensor's clock with its fraction counter.
    std::map<uint32_t, uint32_t> config{{C::SlowAhbSource, 5u << 8 | 14}, {C::AxiSource, 2u << 8 | 3}, {C::Cci1Source, 2u << 8 | 31},
                                        {C::Mclk4Source, 2u << 12 | 1u << 8 | 19}, {C::FastAhbSource, 0}, {C::CphyRxSource, 0},
                                        {C::Csi4TimerSource, 0}, {C::CsidSource, 1u << 8 | 7}, {C::Ife0Source, 0}};
    std::map<uint32_t, uint32_t> live = config, pending;          // the configuration in use
    std::map<uint32_t, uint32_t> sourceOf{{C::CpasAhb, C::SlowAhbSource}, {C::Axi, C::AxiSource}, {C::Cci1, C::Cci1Source}, {C::Mclk4, C::Mclk4Source},
                                          {C::AxiNrt, C::AxiSource}, {C::CoreAhb, C::SlowAhbSource}, {C::CpasFastAhb, C::FastAhbSource},
                                          {C::CpasIfe0, C::Ife0Source}, {C::Csid, C::CsidSource}, {C::CsidCsiphyRx, C::CphyRxSource},
                                          {C::Csiphy4, C::CphyRxSource}, {C::Csi4Timer, C::Csi4TimerSource}, {C::Ife0, C::Ife0Source},
                                          {C::Ife0FastAhb, C::FastAhbSource}};
    std::map<uint32_t, bool> asked;
    std::map<uint32_t, Pll> plls{{C::Pll0, {}}, {C::Pll3, {}}};
    std::map<uint32_t, uint32_t> domains{{C::TitanTop, 1 | 0x8u << 16 | 1u << 1}, {C::Ife0Domain, 1 | 1u << 2}};     // collapsed, odd waits
    std::map<uint32_t, bool> domainOn;
    bool stuckDomain = false, stuckSource = false, dead = false;
    uint32_t stuckDomainAt = C::TitanTop;
    unsigned writes = 0;

    bool reachable() { return !dead && (main.regs[0x26004] & 1); }
    bool pllRuns(uint32_t at) {
        const Pll &p = plls[at];
        return !p.broken && (p.mode & 4) && (p.opmode & 1) && (p.l >> 16) == 0x4444 && p.config[0] == 0x20485699 && p.config[1] == 0x00182261 &&
               p.config[2] == 0x82aa299c && p.userHigh == 5 && p.test[1] == 3 && p.test[2] == 0x9000 && p.test[3] == 0x34;
    }
    // Hz of what a source's configuration selects, 0 if that does not run.
    uint64_t rate(uint32_t rcg, uint32_t value) {
        const uint32_t select = value >> 8 & 7, divider = value & 0x1f;
        uint64_t hz = 0;
        if (value & 0x3000) return 0;
        if (select == 0) hz = 19200000;
        else if (rcg == C::Ife0Source) {
            const Pll &p = plls[C::Pll3];
            if (select == 6 && pllRuns(C::Pll3) && (p.mode & 1) && (p.user & 7) == 7 && (p.user >> 10 & 0xf) == 1) hz = 19200000ull * (p.l & 0xffff) / 2;
        } else if (rcg != C::Mclk4Source && select >= 1 && select <= 3) {
            const Pll &p = plls[C::Pll0];
            const uint64_t vco = 19200000ull * (p.l & 0xffff) + 19200000ull * p.alpha / 65536;
            if (pllRuns(C::Pll0) && (p.mode & 1) && (p.user & 7) == 7 && (p.user >> 10 & 0xf) == 1 && (p.user >> 14 & 0xf) == 2)
                hz = select == 1 ? vco : select == 2 ? vco / 2 : vco / 3;
        }
        return divider ? hz * 2 / (divider + 1) : hz;      // 0: not divided
    }
    bool runs(uint32_t branch) {
        const uint32_t rcg = sourceOf[branch];
        const bool ife = branch == C::Ife0 || branch == C::CpasIfe0 || branch == C::Ife0FastAhb;
        return domainOn[C::TitanTop] && (!ife || domainOn[C::Ife0Domain]) && asked[branch] && rate(rcg, live[rcg]) != 0;
    }
    uint64_t hz(uint32_t branch) { return runs(branch) ? rate(sourceOf[branch], live[sourceOf[branch]]) : 0; }
    uint32_t read(uint32_t reg) {
        if (!reachable()) return ~0u;
        for (auto &[at, value] : domains) {
            if (reg == at) return value | (domainOn[at] ? 1u << 31 : 0);
            if (reg == at + 4) return domainOn[at] ? 1u << 16 : (value & 1) && !(at == stuckDomainAt && stuckDomain && false) ? 1u << 15 : 0;
        }
        if (sourceOf.count(reg)) return (asked[reg] ? 1u : 0) | (runs(reg) ? 0 : 1u << 31);
        for (auto &[rcg, value] : config) {
            if (reg == rcg) return pending.count(rcg) ? 1 : 0;
            if (reg == rcg + 4) return value;
        }
        for (auto &[at, p] : plls) {
            if (reg == at) return p.mode | (pllRuns(at) ? 1u << 31 : 0);
            if (reg == at + 4) return p.opmode;
            if (reg == at + 0x18) return p.user;
        }
        CHECK(!"read of a register that the driver has no business with");
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK(reachable());
        ++writes;
        for (auto &[at, current] : domains) {
            if (reg != at) continue;
            const bool set = !(value & 6) && (value >> 12 & 0xfff) == 0x22f;      // by registers, Linux's waits
            CHECK(set || ((value & 1) && value == (current | 1)));             // or the same again, off
            CHECK(at == C::TitanTop || domainOn[C::TitanTop]);           // the inner domain only inside the outer one
            current = value & ~(1u << 31);
            if (!(stuckDomain && at == stuckDomainAt)) domainOn[at] = !(value & 1);
            if (!domainOn[at]) {
                // No clock left on in a domain that goes off, and the inner domain goes first.
                for (auto &[branch, on] : asked) CHECK(!on || (at == C::Ife0Domain && branch != C::Ife0 && branch != C::CpasIfe0 && branch != C::Ife0FastAhb));
                CHECK(at == C::Ife0Domain || !domainOn[C::Ife0Domain]);
            }
            return;
        }
        if (sourceOf.count(reg)) {
            CHECK(!(value & ~1u & ~(1u << 31)));
            if (value & 1) CHECK(domainOn[C::TitanTop] && rate(sourceOf[reg], config[sourceOf[reg]]) != 0);   // only from something that runs
            asked[reg] = value & 1;
            return;
        }
        for (auto &[rcg, current] : config) {
            if (reg == rcg + 4) { CHECK(domainOn[C::TitanTop]); current = value; return; }
            if (reg == rcg) {
                CHECK(domainOn[C::TitanTop] && (value & 1));
                if (stuckSource || rate(rcg, current) == 0) pending[rcg] = 1;      // a source that does not run is never taken
                else live[rcg] = current;
                return;
            }
        }
        for (auto &[at, p] : plls) {
            if (reg < at || reg > at + 0x38) continue;
            CHECK(domainOn[C::TitanTop]);
            // No source may hang on a PLL that stops or changes.
            const bool stops = (reg == at && !(value & 1)) || (reg == at + 4 && !(value & 1)) || (reg == at + 0x18 && (value & 7) != 7) || reg == at + 0x10;
            if (stops) for (auto &[rcg, v] : live) CHECK(at == C::Pll3 ? !(rcg == C::Ife0Source && (v >> 8 & 7)) : rcg == C::Ife0Source || !(v >> 8 & 7) || rcg == C::Mclk4Source || rate(rcg, v) == 0);
            switch (reg - at) {
            case 0x0: p.mode = value & 7; break;
            case 0x4: p.opmode = value; break;
            case 0x10: p.l = value; break;
            case 0x14: p.alpha = value; break;
            case 0x18: CHECK(!(value & 7) || pllRuns(at)); p.user = value; break;      // outputs only once it has locked
            case 0x1c: p.userHigh = value; break;
            case 0x20: case 0x24: case 0x28: p.config[(reg - at - 0x20) / 4] = value; break;
            case 0x2c: case 0x30: case 0x34: case 0x38: p.test[(reg - at - 0x2c) / 4] = value; break;
            default: CHECK(!"an unknown PLL register");
            }
            return;
        }
        CHECK(!"write to a register that the driver has no business with (another PLL?)");
    }
    void delay(unsigned) {}
};

static void testClocks()
{
    using Clock = a14::CamClock<MainClocks, CameraClocks>;
    {
        MainClocks main;
        CameraClocks cc{main};
        Clock clock{main, cc};
        CHECK(clock.on() == 0);
        CHECK(cc.domainOn[clock.TitanTop] && (cc.domains[clock.TitanTop] & 1u << 11) && cc.runs(clock.Axi) && cc.runs(clock.CpasAhb) &&
              cc.runs(clock.Cci1) && !cc.runs(clock.Mclk4));
        CHECK(clock.sensorClock(true) && cc.hz(clock.Mclk4) == 19200000);
        CHECK(clock.sensorClock(false) && !cc.runs(clock.Mclk4));
        CHECK(clock.sensorClock(true));
        clock.off();                    // with the sensor's clock still on
        CHECK(!cc.domainOn[clock.TitanTop]);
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
        Clock clock{main, cc};
        CHECK(clock.on() == 1);
        clock.off();
        CHECK(!cc.writes);
    }
    {   // The domain does not come up: no clock is asked for.
        MainClocks main;
        CameraClocks cc{main};
        cc.stuckDomain = true;
        Clock clock{main, cc};
        CHECK(clock.on() == 2);
        clock.off();
        for (auto &[branch, on] : cc.asked) CHECK(!on);
    }
    {   // A source that does not take the crystal: its clock is not switched on.
        MainClocks main;
        CameraClocks cc{main};
        cc.stuckSource = true;
        Clock clock{main, cc};
        CHECK(clock.on() == 3);
        CHECK(!clock.sensorClock(true) && !cc.asked[clock.Mclk4]);
        clock.off();
        CHECK(!cc.domainOn[clock.TitanTop]);
    }
    {   // The picture path: the rates that Linux asks for, and everything back on the crystal and off afterwards. Twice.
        MainClocks main;
        CameraClocks cc{main};
        Clock clock{main, cc};
        CHECK(clock.on() == 0 && clock.sensorClock(true));
        for (unsigned round = 0; round < 2; ++round) {
            CHECK(clock.pictureOn() == 0);
            CHECK(cc.hz(clock.Axi) == 400000000 && cc.hz(clock.AxiNrt) == 400000000 && cc.hz(clock.CpasFastAhb) == 80000000 &&
                  cc.hz(clock.Ife0FastAhb) == 80000000 && cc.hz(clock.Csid) == 300000000 && cc.hz(clock.CsidCsiphyRx) == 300000000 &&
                  cc.hz(clock.Csiphy4) == 300000000 && cc.hz(clock.Csi4Timer) == 266666666 && cc.hz(clock.Ife0) == 345600000 &&
                  cc.hz(clock.CpasIfe0) == 345600000 && cc.hz(clock.CoreAhb) == 19200000);
            CHECK(clock.kTimerHz / 2 == cc.hz(clock.Csi4Timer) / 2);
            CHECK(cc.hz(clock.Cci1) == 19200000 && cc.hz(clock.Mclk4) == 19200000 && cc.hz(clock.CpasAhb) == 19200000);    // untouched
            CHECK(cc.domainOn[clock.Ife0Domain] && (main.regs[clock.GccHfAxi] & 1) && (main.regs[clock.GccSfAxi] & 1));
            clock.pictureOff();
            CHECK(!cc.domainOn[clock.Ife0Domain] && !(cc.plls[clock.Pll0].mode & 1) && !cc.plls[clock.Pll0].opmode && !cc.plls[clock.Pll3].opmode);
            for (uint32_t branch : clock.kBranches) CHECK(!cc.asked[branch]);
            for (auto &[rcg, value] : cc.live) CHECK(!(value >> 8 & 7) || rcg == clock.SlowAhbSource || rcg == clock.Cci1Source || rcg == clock.Mclk4Source);
            CHECK(cc.hz(clock.Axi) == 19200000 && cc.hz(clock.Cci1) == 19200000 && cc.hz(clock.Mclk4) == 19200000);       // the bus still works
            CHECK(!(main.regs[clock.GccHfAxi] & 1) && !(main.regs[clock.GccSfAxi] & 1));
        }
        clock.off();
        CHECK(!cc.domainOn[clock.TitanTop]);
    }
    // Each thing that can fail on the way: the step is named, and pictureOff() leaves nothing on a PLL.
    for (unsigned fault = 0; fault < 4; ++fault) {
        MainClocks main;
        CameraClocks cc{main};
        Clock clock{main, cc};
        CHECK(clock.on() == 0);
        if (fault == 0) cc.plls[clock.Pll0].broken = true;
        if (fault == 1) cc.plls[clock.Pll3].broken = true;
        if (fault == 2) { cc.stuckDomain = true; cc.stuckDomainAt = clock.Ife0Domain; }
        if (fault == 3) cc.stuckSource = true;
        const int step = clock.pictureOn();
        CHECK(step == (fault == 0 ? 20 : fault == 1 ? 21 : fault == 2 ? 40 : 30));
        cc.stuckSource = false;
        clock.pictureOff();
        for (uint32_t branch : clock.kBranches) CHECK(!cc.asked[branch]);
        CHECK(!(cc.plls[clock.Pll0].mode & 1) && !(cc.plls[clock.Pll3].mode & 1));
        if (fault != 3) CHECK(cc.hz(clock.Axi) == 19200000);
        clock.off();
    }
}

// ---- The sensor's power and the light ----

struct Laptop {
    bool light = false, lightBroken = false, clockOn = false, supplies[2] = {}, held = true;
    int failAt = -1;        // 0 clock, 1 and 2 the supplies
    uint64_t now = 0, releasedAt = 0, supplyAt = 0;
    std::vector<std::string> steps;
    std::function<void()> tick;     // what else happens as time passes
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
    void sleep(unsigned ms) { for (unsigned i = 0; i < ms; ++i) { ++now; if (tick) tick(); } }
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

// ---- The lanes' receiver: its reset and version ----

struct PhyModel {
    using P = a14::CamPhy<PhyModel>;
    std::map<uint32_t, uint32_t> regs;
    bool dead = false, wasReset = false;
    uint64_t now = 0, resetAt = 0;
    Laptop *laptop = nullptr;
    unsigned waits = 0;
    // The clock lane and both data lanes are on, and every lane waits as long as the link's speed asks for.
    bool lanes() {
        for (uint32_t reg : {0x0008u, 0x0408u, 0x0808u, 0x0c08u, 0x0e08u}) if (regs[reg] != 0x12) return false;
        return wasReset && (regs[0x1014] & 0x85) == 0x85 && (regs[0x1018] & 1) && regs[0x1000] == 0;
    }
    uint32_t read(uint32_t reg) {
        if (dead) return ~0u;
        if (reg >= 0x10b0 + 4 * 12 && reg < 0x10b0 + 4 * 16) return regs[0x1018] == 2 ? 0x20010201u >> (8 * ((reg - 0x10b0) / 4 - 12)) & 0xff : 0;
        CHECK(!"read of an unknown receiver register");
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        bool known = reg >= 0x1000 && reg < 0x1000 + 4 * 22;
        for (const P::Lane &lane : P::kLanes) known |= lane.reg == reg;
        CHECK(!dead && known && value < 0x100);
        if (reg == 0x1000 && value == 1) resetAt = now;
        if (reg == 0x1000 && value == 0 && regs[0x1000] == 1) { CHECK(now - resetAt >= 5); wasReset = true; }
        regs[reg] = value;
    }
    void delay(unsigned) { ++waits; }
    void sleep(unsigned ms) { now += ms; if (laptop) laptop->sleep(ms); }
};

static void testPhy()
{
    PhyModel io;
    a14::CamPhy<PhyModel> phy{io};
    phy.reset();
    CHECK(io.wasReset && phy.version() == 0x20010201 && io.regs[0x1018] == 0);
    PhyModel gone;
    gone.dead = true;
    a14::CamPhy<PhyModel> none{gone};
    gone.dead = false; none.reset(); gone.dead = true;
    CHECK(io.regs[0x1000] == 0);
    // Linux's numbers for this link: 400 MHz, a timer of 266.67 MHz.
    CHECK(PhyModel::P::settle(400000000, 266666667) == 0x12 && sizeof(PhyModel::P::kLanes) / sizeof(PhyModel::P::kLanes[0]) == 90);
    CHECK(!io.lanes());
    phy.lanesOn(2, 0x12);
    CHECK(io.lanes() && io.waits == 5 && io.regs[0x1014] == 0xd5 && io.regs[0x101c] == 0x7a);
    for (unsigned i = 11; i < 22; ++i) CHECK(io.regs[0x1000 + 4 * i] == 0);
    phy.lanesOff();
    CHECK(!io.lanes() && io.regs[0x1014] == 0 && io.regs[0x1018] == 0);
}

// ---- A picture's way into memory, by Linux camss-csid-680.c and camss-vfe-680.c ----

struct Rig;
struct CsidModel {
    using C = a14::CamCsid<CsidModel, CsidModel>;
    Rig *rig = nullptr;
    bool isWrapper = false, deaf = false;
    std::map<uint32_t, uint32_t> regs;
    uint32_t top = 0, rx = 0, done = 0, rdi = 0, packets = 0;
    unsigned resets = 0;
    uint32_t read(uint32_t reg);
    void write(uint32_t reg, uint32_t value);
    void sleep(unsigned ms);
    bool streams() { return (regs[C::RdiCfg0] == (1u << 31 | 0xfu << 12 | 0x2bu << 16)) && regs[C::RdiCtrl] == 1 && regs[C::RxCfg0] == 0x00500101 && regs[C::RxCfg1] == 1 && resets; }
};
struct WriterModel {
    using W = a14::CamWriter<WriterModel>;
    Rig *rig = nullptr;
    std::map<uint32_t, uint32_t> regs;
    uint32_t read(uint32_t reg) {
        CHECK(reg == W::LastAddress || reg == W::Violation || reg == W::Overflow || reg == W::ImageViolation);
        return regs[reg];
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK((reg >= W::Cfg && reg <= W::PrefetchMost) || reg == W::TopMask || reg == W::TopMask + 4 || reg == W::BusMask || reg == W::BusMask + 4);
        regs[reg] = value;
    }
    void sleep(unsigned ms);
    bool set() { return regs[W::Cfg] == 1 && regs[W::Image0] == (1092u << 16 | 2416 >> 4) && regs[W::Image2] == 2416 && regs[W::FrameBytes] == 2416 * 1092 && regs[W::DropPattern] == 1 && !regs[W::DropPeriod]; }
};
struct Rig {
    static constexpr uint32_t kBase = 0x9c000000, kPicture = 2416 * 1092;
    Laptop laptop;
    Board board{laptop};
    a14::CamPower<Board> power{board};
    Bus busIo;
    a14::Cci<Bus> bus{busIo};
    PhyModel phyIo;
    CsidModel csidIo, wrapperIo;
    WriterModel writerIo;
    std::vector<uint8_t> memory = std::vector<uint8_t>(5 * kPicture, 0x5a);
    bool strays = false, quiet = false;     // a writer that moves on by itself; a sensor whose pictures never arrive
    bool pending = false;
    uint32_t taken = 0, writing = 0, seed = 1;
    unsigned written = 0, sinceLast = 0;

    Rig() {
        busIo.laptop = phyIo.laptop = &laptop;
        csidIo.rig = wrapperIo.rig = writerIo.rig = this;
        wrapperIo.isWrapper = true;
        laptop.tick = [this] { tick(); };
    }
    bool sensorSends() { return laptop.sensorAnswers() && busIo.sensor[0x0100] == 1; }
    // One millisecond. A picture every 33 of them while the sensor sends.
    void tick() {
        if (!sensorSends()) { sinceLast = 0; writing = 0; return; }
        CHECK(laptop.light);                                    // never a picture without the light
        // A picture starts every 33 ms and ends 16 ms later; the writer takes a new address at the start.
        if (++sinceLast == 17 && !quiet && phyIo.lanes()) {
            csidIo.packets += 1092;
            if (!csidIo.streams() || wrapperIo.regs[0] != 0x101) return;
            csidIo.rdi |= 1u << 12;
            if (pending && !(strays && taken)) { taken = writerIo.regs[WriterModel::W::Address]; pending = false; csidIo.rdi |= 1u << 23; }
            writing = writerIo.set() ? taken : 0;
            if (strays && taken) taken += writerIo.regs[WriterModel::W::FrameBytes];
        }
        if (sinceLast < 33) return;
        sinceLast = 0;
        const uint32_t taken = writing;
        writing = 0;
        if (!taken) return;
        CHECK(taken >= kBase && taken - kBase + kPicture <= memory.size());     // the memory behind the buffer is someone else's
        for (uint32_t i = 0; i < kPicture; ++i) memory[taken - kBase + i] = uint8_t((seed = seed * 1103515245 + 12345) >> 16);
        writerIo.regs[WriterModel::W::LastAddress] = taken;
        csidIo.done |= 1u << 14;
        ++written;
    }
    // The sensor holds exactly what Linux's tables leave in it.
    bool sensorSet() {
        using S = a14::CamSensor<a14::Cci<Bus>, a14::CamPower<Board>>;
        std::map<uint16_t, uint8_t> want;
        for (const auto &s : S::kMode) want[s.reg] = s.value;
        for (const auto &s : S::kTwoLanes) want[s.reg] = s.value;
        for (auto &[reg, value] : want) if (!busIo.sensor.count(reg) || busIo.sensor[reg] != value) return false;
        return want.size() == 220 && want[0x0305] == 0x90 && want[0x380e] == 0x09;
    }
    bool allOff() {
        return !writerIo.regs[WriterModel::W::Cfg] && !(csidIo.regs[CsidModel::C::RdiCfg0] >> 31) && !csidIo.regs[CsidModel::C::RdiCtrl] && !phyIo.lanes() &&
               busIo.sensor[0x0100] == 0;
    }
};
uint32_t CsidModel::read(uint32_t reg)
{
    CHECK(!isWrapper);
    switch (reg) {
    case C::TopStatus: return top;
    case C::RxStatus: return rx;
    case C::DoneStatus: return done;
    case C::RdiStatus: return rdi;
    case C::Packets: return packets;
    case C::CrcErrors: return 0;
    }
    CHECK(!"read of an unknown decoder register");
    return 0;
}
void CsidModel::write(uint32_t reg, uint32_t value)
{
    if (isWrapper) { CHECK(reg == 0); regs[reg] = value; return; }
    switch (reg) {
    case C::TopClear: top &= ~value; return;
    case C::RxClear: rx &= ~value; return;
    case C::DoneClear: done &= ~value; return;
    case C::RdiClear: rdi &= ~value; return;
    case C::IrqCmd: CHECK(value == 1); return;
    case C::ResetCmd:
        CHECK(value == 3 && regs[C::ResetCfg] == 0x11);
        ++resets;
        if (!deaf) top |= 1;
        return;
    case C::RegUpdate:
        CHECK(value == 0 || value == C::UpdateRdi0);
        if (value) rig->pending = true;
        return;
    case C::ResetCfg: case C::TopMask: case C::DoneMask: case C::RdiMask: case C::RdiMask + 0x10: case C::RdiMask + 0x20: case C::RdiMask + 0x30:
    case C::RxCfg0: case C::RxCfg1: case C::RdiCfg0: case C::RdiCtrl: case C::RdiCfg1: case C::DropPeriod: case C::IrqPattern: case C::IrqPeriod:
        regs[reg] = value;
        return;
    }
    CHECK(!"write to an unknown decoder register");
}
void CsidModel::sleep(unsigned ms) { rig->laptop.sleep(ms); }
void WriterModel::sleep(unsigned ms) { rig->laptop.sleep(ms); }

static void testPictures()
{
    using Sensor = a14::CamSensor<a14::Cci<Bus>, a14::CamPower<Board>>;
    const auto shoot = [](Rig &rig, unsigned wanted, unsigned mostMs) {
        Sensor sensor{rig.bus, rig.power, 1, 0x36};
        a14::CamPhy<PhyModel> phy{rig.phyIo};
        a14::CamCsid<CsidModel, CsidModel> csid{rig.csidIo, rig.wrapperIo};
        a14::CamWriter<WriterModel> writer{rig.writerIo};
        phy.reset();
        return a14::camCapture(sensor, phy, csid, writer, rig.writerIo, Rig::kBase, 3 * Rig::kPicture, 2416, 1092, 266666667, wanted, mostMs);
    };
    const auto behind = [](Rig &rig) { return a14::camCount(rig.memory.data() + Rig::kPicture, 2416, 4 * 1092, 0x5a).changed; };
    // The good way: four pictures, all into the same place, and nothing afterwards.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        const a14::CamShot shot = shoot(rig, 4, 1000);
        CHECK(shot.sensorError == 0 && shot.decoderReset && shot.sensorStopped && !shot.strayed && shot.pictures == 4 && rig.written == 4);
        CHECK(shot.settings == 224 && rig.sensorSet() && shot.updates == 4 && shot.ms < 200);
        CHECK(shot.firstAddress == Rig::kBase && shot.lastAddress == Rig::kBase && shot.packets == 4 * 1092 && !shot.crcErrors);
        CHECK((shot.rdi & 1u << 23) && rig.allOff());
        const a14::CamCount count = a14::camCount(rig.memory.data(), 2416, 1092, 0x5a);
        CHECK(count.lines == 1092 && count.changed > Rig::kPicture / 100 * 99 && count.kinds == 256 && behind(rig) == 0);
        rig.laptop.sleep(300);
        CHECK(rig.written == 4);
        rig.power.off();
        CHECK(!rig.laptop.light);
    }
    // No power, so no light: the sensor is not even asked.
    {
        Rig rig;
        CHECK(rig.bus.start(1));
        const a14::CamShot shot = shoot(rig, 4, 100);
        CHECK(shot.sensorError == Sensor::Refused && shot.settings == 0 && shot.pictures == 0 && shot.ms == 0 && rig.written == 0 && rig.allOff());
        CHECK(rig.busIo.sensor.size() == 3);
    }
    // A light that went out behind the driver's back.
    {
        struct Dark : Board { bool lightIsOn() { return false; } };
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        Dark dark{rig.laptop};
        a14::CamPower<Dark> power{dark};
        power.powered = true;
        a14::CamSensor<a14::Cci<Bus>, a14::CamPower<Dark>> sensor{rig.bus, power, 1, 0x36};
        CHECK(sensor.start() == sensor.Refused && rig.busIo.sensor[0x0100] == 0 && rig.busIo.sensor.size() == 3);
    }
    // A writer that moves on by itself: stopped before it leaves the buffer. The model's memory ends where the buffer ends.
    {
        Rig rig;
        rig.strays = true;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        const a14::CamShot shot = shoot(rig, 30, 1000);
        CHECK(shot.strayed && shot.pictures == 4 && rig.written == 4 && shot.lastAddress == Rig::kBase + 3 * Rig::kPicture && rig.allOff());
        CHECK(behind(rig) != 0);
        rig.laptop.sleep(300);
        CHECK(rig.written == 4);
    }
    // Pictures that never arrive: it gives up after its time and leaves everything off.
    {
        Rig rig;
        rig.quiet = true;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        const a14::CamShot shot = shoot(rig, 4, 500);
        CHECK(!shot.sensorError && shot.pictures == 0 && shot.ms == 500 && !shot.strayed && !shot.firstAddress && shot.packets == 0 && rig.allOff());
        CHECK(a14::camCount(rig.memory.data(), 2416, 5 * 1092, 0x5a).changed == 0);
    }
    // A decoder that never says that its reset is done: noted, and the rest goes on.
    {
        Rig rig;
        rig.csidIo.deaf = true;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        const a14::CamShot shot = shoot(rig, 2, 1000);
        CHECK(!shot.decoderReset && shot.pictures == 2 && rig.allOff());
    }
    // The bus fails in the middle of the settings: the sensor is never started.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        rig.busIo.silent = true;
        const a14::CamShot shot = shoot(rig, 4, 100);
        CHECK(shot.sensorError == rig.bus.TimedOut && shot.settings == 0 && shot.pictures == 0 && !shot.sensorStopped && rig.written == 0);
        CHECK(rig.busIo.sensor[0x0100] == 0 && !rig.phyIo.lanes() && !rig.writerIo.regs[WriterModel::W::Cfg]);
    }
    // A buffer that is too small or wraps is refused before anything is touched.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        Sensor sensor{rig.bus, rig.power, 1, 0x36};
        a14::CamPhy<PhyModel> phy{rig.phyIo};
        a14::CamCsid<CsidModel, CsidModel> csid{rig.csidIo, rig.wrapperIo};
        a14::CamWriter<WriterModel> writer{rig.writerIo};
        (void)a14::camCapture(sensor, phy, csid, writer, rig.writerIo, Rig::kBase, Rig::kPicture - 1, 2416, 1092, 266666667, 4, 100);
        (void)a14::camCapture(sensor, phy, csid, writer, rig.writerIo, 0xfff00000, 3 * Rig::kPicture, 2416, 1092, 266666667, 4, 100);
        (void)a14::camCapture(sensor, phy, csid, writer, rig.writerIo, 0, 3 * Rig::kPicture, 2416, 1092, 266666667, 4, 100);
        CHECK(rig.csidIo.resets == 0 && rig.writerIo.regs.empty() && rig.busIo.sensor.size() == 3);
    }
    // The count says nothing but numbers.
    {
        std::vector<uint8_t> bytes(32 * 4, 0x5a);
        bytes[5] = 1; bytes[6] = 2; bytes[40] = 2; bytes[100] = 0x5a;
        const a14::CamCount count = a14::camCount(bytes.data(), 32, 4, 0x5a);
        CHECK(count.changed == 3 && count.lines == 2 && count.kinds == 3);
    }
}

// ---- Pictures one after the other, in three buffers in turn ----

static void testStream()
{
    using Sensor = a14::CamSensor<a14::Cci<Bus>, a14::CamPower<Board>>;
    const uint32_t turns[3] = {Rig::kBase, Rig::kBase + Rig::kPicture, Rig::kBase + 2 * Rig::kPicture};
    const auto stream = [&](Rig &rig, unsigned mostMs, auto each) {
        Sensor sensor{rig.bus, rig.power, 1, 0x36};
        a14::CamPhy<PhyModel> phy{rig.phyIo};
        a14::CamCsid<CsidModel, CsidModel> csid{rig.csidIo, rig.wrapperIo};
        a14::CamWriter<WriterModel> writer{rig.writerIo};
        phy.reset();
        return a14::camStream(sensor, phy, csid, writer, rig.writerIo, turns, 3, 2416, 1092, 266666667, mostMs, each);
    };
    // Each finished picture is whole in its buffer while the next is written into another, and the buffers take turns.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        std::vector<unsigned> order;
        std::vector<uint8_t> before;
        const a14::CamRun run = stream(rig, 400, [&](unsigned index, unsigned number) {
            CHECK(number == order.size() + 1 && rig.writerIo.regs[WriterModel::W::LastAddress] == turns[index]);
            // The buffer handed out before this one has not been written again.
            if (!order.empty()) CHECK(std::equal(before.begin(), before.end(), rig.memory.begin() + order.back() * Rig::kPicture));
            before.assign(rig.memory.begin() + index * Rig::kPicture, rig.memory.begin() + (index + 1) * Rig::kPicture);
            order.push_back(index);
            return true;
        });
        CHECK(!run.sensorError && run.decoderReset && run.sensorStopped && !run.strayed && run.late == 0 && run.ms == 400);
        CHECK(run.pictures == 12 && order.size() == 12 && rig.written == 12 && rig.allOff());
        for (unsigned i = 0; i < order.size(); ++i) CHECK(order[i] == i % 3);
        CHECK(a14::camCount(rig.memory.data() + 3 * Rig::kPicture, 2416, 2 * 1092, 0x5a).changed == 0);
        rig.laptop.sleep(200);
        CHECK(rig.written == 12);
    }
    // An app's run (stage 4): no end of its own, 19 ms of work on every picture, and a wish to stop that counts within a millisecond,
    // also while no picture comes. Nothing is late, and everything is off afterwards.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        uint32_t stop = 0;
        unsigned handed = 0;
        Sensor sensor{rig.bus, rig.power, 1, 0x36};
        a14::CamPhy<PhyModel> phy{rig.phyIo};
        a14::CamCsid<CsidModel, CsidModel> csid{rig.csidIo, rig.wrapperIo};
        a14::CamWriter<WriterModel> writer{rig.writerIo};
        phy.reset();
        const a14::CamRun run = a14::camStream(sensor, phy, csid, writer, rig.writerIo, turns, 3, 2416, 1092, 266666667, ~0u,
            [&](unsigned, unsigned number) {
                rig.laptop.sleep(19);
                handed = number;
                if (number == 20) stop = 1;
                return true;
            }, &stop);
        CHECK(handed == 20 && run.late == 0 && !run.strayed && run.sensorStopped && run.pictures == 20 && rig.written == 20 && rig.allOff());
        const a14::CamRun none = a14::camStream(sensor, phy, csid, writer, rig.writerIo, turns, 3, 2416, 1092, 266666667, ~0u,
            [&](unsigned, unsigned) { CHECK(false); return true; }, &stop);
        CHECK(none.ms == 0 && none.sensorStopped && rig.allOff());
    }
    // A "taken" that belongs to no address (a14-usb-65: after 30 s no picture came any more, and none at the next starts): the pictures
    // go on, and so do they when one was already waiting before the start.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        rig.csidIo.rdi |= 1u << 23;
        unsigned handed = 0;
        const a14::CamRun run = stream(rig, 600, [&](unsigned index, unsigned number) {
            CHECK(rig.writerIo.regs[WriterModel::W::LastAddress] == turns[index]);
            if (number == 5) rig.csidIo.rdi |= 1u << 23;
            handed = number;
            return true;
        });
        CHECK(handed >= 17 && run.late <= 1 && !run.strayed && rig.allOff());
    }
    // A caller that takes too long: the pictures that went over an old one are counted, not handed out, and the turns go on.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        std::vector<unsigned> order;
        const a14::CamRun run = stream(rig, 600, [&](unsigned index, unsigned number) {
            CHECK(rig.writerIo.regs[WriterModel::W::LastAddress] == turns[index]);
            order.push_back(index);
            if (number == 3) rig.laptop.sleep(80);
            return true;
        });
        CHECK(run.late >= 1 && run.late <= 3 && !run.strayed && order.size() + run.late <= run.pictures && order.size() >= 12 && rig.allOff());
    }
    // The caller ends it; a stray writer ends it; a buffer at address 0 is refused.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        const a14::CamRun run = stream(rig, 1000, [&](unsigned, unsigned number) { return number < 2; });
        CHECK(run.pictures == 2 && run.ms < 100 && rig.allOff());
        Rig stray;
        stray.strays = true;
        CHECK(stray.bus.start(1) && stray.power.on() == 0);
        unsigned handed = 0;
        const a14::CamRun gone = stream(stray, 1000, [&](unsigned, unsigned) { ++handed; return true; });
        CHECK(gone.strayed && stray.written <= 5 && stray.allOff());
        Rig none;
        CHECK(none.bus.start(1) && none.power.on() == 0);
        Sensor sensor{none.bus, none.power, 1, 0x36};
        a14::CamPhy<PhyModel> phy{none.phyIo};
        a14::CamCsid<CsidModel, CsidModel> csid{none.csidIo, none.wrapperIo};
        a14::CamWriter<WriterModel> writer{none.writerIo};
        const uint32_t bad[3] = {Rig::kBase, 0, Rig::kBase};
        (void)a14::camStream(sensor, phy, csid, writer, none.writerIo, bad, 3, 2416, 1092, 266666667, 100, [](unsigned, unsigned) { return true; });
        CHECK(none.csidIo.resets == 0 && none.writerIo.regs.empty());
    }
    // Exposure and gain reach the sensor as Linux writes them, and only while it makes pictures and within its range.
    {
        Rig rig;
        CHECK(rig.bus.start(1) && rig.power.on() == 0);
        Sensor sensor{rig.bus, rig.power, 1, 0x36};
        CHECK(sensor.expose(1132, 0x10) == Sensor::Refused);
        CHECK(sensor.start() == 0 && sensor.expose(0x123, 0x2a) == 0);
        CHECK(rig.busIo.sensor[0x3501] == 0x01 && rig.busIo.sensor[0x3502] == 0x23 && rig.busIo.sensor[0x3508] == 0x02 && rig.busIo.sensor[0x3509] == 0xa0);
        CHECK(sensor.expose(3, 0x10) == Sensor::Refused && sensor.expose(2321, 0x10) == Sensor::Refused && sensor.expose(100, 0xf9) == Sensor::Refused &&
              sensor.expose(100, 0xf) == Sensor::Refused && sensor.expose(2320, 0xf8) == 0);
        CHECK(sensor.stop());
    }
}

// ---- Exposure: a sensor whose level follows time x gain, two pictures late ----

static void testExposure()
{
    // light: the level that one line of exposure at gain 1 gives, in 1/1000.
    for (uint64_t light : {1ull, 7ull, 40ull, 300ull, 2500ull, 20000ull, 150000ull, 4000000ull}) {
        a14::CamExposure exposure{4, 2320, 0x10, 0xf8, 0x46c, 0x10};
        std::deque<uint32_t> coming;
        const auto level = [&] { return uint32_t(std::min<uint64_t>(959, light * exposure.lines * exposure.gain / 16 / 1000)); };
        for (unsigned i = 0; i < 2; ++i) coming.push_back(level());
        unsigned pictures = 0;
        for (; pictures < 60 && !exposure.settled; ++pictures) {
            coming.push_back(level());
            const uint32_t seen = coming.front();
            coming.pop_front();
            if (pictures % 4 == 0) (void)exposure.step(seen);
            CHECK(exposure.lines >= 4 && exposure.lines <= 2320 && exposure.gain >= 0x10 && exposure.gain <= 0xf8);
            CHECK(exposure.gain == 0x10 || exposure.lines == 2320);     // gain only once the time is at its longest
        }
        const bool darkest = exposure.lines == 2320 && exposure.gain == 0xf8, brightest = exposure.lines == 4 && exposure.gain == 0x10;
        CHECK(exposure.settled && pictures <= 40 && exposure.steps <= 8);
        const uint32_t aim = a14::CamExposure::kAim;
        CHECK((level() * 10 >= aim * 8 && level() * 10 <= aim * 12) || (darkest && level() * 10 < aim * 8) || (brightest && level() * 10 > aim * 12));
    }
    // In the band nothing moves.
    a14::CamExposure still{4, 2320, 0x10, 0xf8, 500, 0x10};
    CHECK(!still.step(200) && !still.step(285) && still.settled && still.lines == 500 && still.steps == 0);
    CHECK(still.step(120) && still.lines == 1000 && !still.settled);
}

// ---- Colour: made-up scenes through the sensor's filter and packing ----

static void testColour()
{
    using C = a14::CamColour;
    struct Rgb { uint32_t r, g, b; };
    // The scene is four fields; each point of the sensor sees one colour of it, plus the black level.
    const auto shoot = [](const Rgb fields[4]) {
        std::vector<uint8_t> raw(C::kStride * C::kHeight, 0);
        for (uint32_t y = 0; y < C::kHeight; ++y) {
            for (uint32_t x = 0; x < C::kWidth; ++x) {
                const Rgb &f = fields[(y >= C::kHeight / 2) * 2 + (x >= C::kWidth / 2)];
                const uint32_t v = 64 + (!(y & 1) ? (!(x & 1) ? f.g : f.b) : (!(x & 1) ? f.r : f.g));
                uint8_t *five = raw.data() + y * C::kStride + x / 4 * 5;
                five[x & 3] = uint8_t(v >> 2);
                five[4] |= uint8_t((v & 3) << (2 * (x & 3)));
            }
        }
        return raw;
    };
    const C plain;
    CHECK(plain.curve[0] == 0 && plain.curve[959] == 255 && plain.curve[240] >= 142 && plain.curve[240] <= 148 && plain.curve[55] >= 75 && plain.curve[540] > 200);
    for (uint32_t v = 1; v <= 959; ++v) CHECK(plain.curve[v] >= plain.curve[v - 1]);
    std::vector<uint16_t> points(C::kRawBytes / 2);
    std::vector<uint8_t> out(C::kOutBytes, 7);
    const auto at = [&](uint32_t x, uint32_t y) { return out.data() + (y * C::kOutWidth + x) * 4; };
    {
        const Rgb fields[4] = {{600, 100, 50}, {50, 700, 80}, {30, 60, 800}, {401, 401, 401}};
        const std::vector<uint8_t> raw = shoot(fields);
        CHECK(C::point(raw.data(), 0, 0) == 100 && C::point(raw.data(), 1, 0) == 50 && C::point(raw.data(), 0, 1) == 600 && C::point(raw.data(), 1927, 1091) == 401);
        plain.convert(raw.data(), points.data(), out.data());
        const auto strong = [](const Rgb &f, unsigned line) {
            const int s = (C::kMix[line][0] * int(f.r) + C::kMix[line][1] * int(f.g) + C::kMix[line][2] * int(f.b)) / 64;
            return uint32_t(std::clamp(s, 0, 959));
        };
        for (const auto &line : C::kMix) CHECK(line[0] + line[1] + line[2] == 64);     // grey stays grey
        // Inside each field every point has the field's colour, whatever filter was over it.
        const uint32_t middles[4][2] = {{400, 300}, {1500, 300}, {400, 800}, {1500, 800}};
        for (unsigned f = 0; f < 4; ++f) {
            for (uint32_t dy = 0; dy < 2; ++dy) {
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    const uint8_t *p = at(middles[f][0] + dx, middles[f][1] + dy);
                    CHECK(p[0] == plain.curve[strong(fields[f], 2)] && p[1] == plain.curve[strong(fields[f], 1)] &&
                          p[2] == plain.curve[strong(fields[f], 0)] && p[3] == 255);
                }
            }
        }
        CHECK(at(400, 300)[2] > 200 && at(400, 300)[0] < 40);       // the red field is red, not blue
        CHECK(at(400, 800)[0] > 200 && at(400, 800)[2] < 40);
        CHECK(at(1500, 800)[0] == at(1500, 800)[1] && at(1500, 800)[1] == at(1500, 800)[2]);
        // The corners of the result come from inside the sensor's picture.
        CHECK(at(0, 0)[3] == 255 && at(1919, 1079)[3] == 255 && at(1919, 1079)[1] == plain.curve[401]);
    }
    // A grey wall under yellowish light: the levels say so, the balance finds it, and the wall comes out nearly grey: a little of
    // the lamp's warmth is left in, red just above green and blue a little below.
    {
        const Rgb wall = {300, 240, 120};
        const Rgb fields[4] = {wall, wall, wall, wall};
        const std::vector<uint8_t> raw = shoot(fields);
        const a14::CamLevels levels = C::levels(raw.data());
        CHECK(levels.red == 300 && levels.green == 240 && levels.blue == 120 && levels.clipped == 0);
        C colour;
        for (unsigned i = 0; i < 40; ++i) colour.balance(levels);
        // Red is not turned down: green and blue go up to it.
        CHECK(colour.redGain == 256 && colour.greenGain >= 317 && colour.greenGain <= 322 && colour.blueGain >= 636 && colour.blueGain <= 643);
        colour.convert(raw.data(), points.data(), out.data());
        const uint8_t *p = at(960, 540);
        CHECK(colour.warmth() == 256);
        CHECK(p[2] >= p[1] + 8 && p[2] <= p[1] + 24 && p[0] + 15 <= p[1] && p[0] + 45 >= p[1] && p[1] >= plain.curve[290] && p[1] <= plain.curve[312]);
        // Daylight, where red needs more than blue, is balanced all the way.
        {
            const Rgb sky = {150, 240, 200};
            const Rgb day[4] = {sky, sky, sky, sky};
            const std::vector<uint8_t> noon = shoot(day);
            C cool;
            for (unsigned i = 0; i < 40; ++i) cool.balance(C::levels(noon.data()));
            CHECK(cool.warmth() == 0 && cool.redGain > cool.blueGain);
            cool.convert(noon.data(), points.data(), out.data());
            CHECK(std::abs(int(p[0]) - int(p[1])) <= 2 && std::abs(int(p[2]) - int(p[1])) <= 2);
            colour.convert(raw.data(), points.data(), out.data());
        }
        // Skin under that light (more red than the wall, less blue) comes out with red above green above blue, not greenish.
        {
            const Rgb skin = {390, 240, 90};
            const Rgb both[4] = {skin, wall, wall, wall};
            const std::vector<uint8_t> face = shoot(both);
            colour.convert(face.data(), points.data(), out.data());
            const uint8_t *s = at(400, 300);
            CHECK(s[2] > s[1] + 20 && s[1] > s[0] + 10);
        }
        // A dark room with the sensor at its end: the picture is lifted, at most four times, and comes back down when there is light.
        {
            const Rgb dim = {50, 50, 50};
            const Rgb four[4] = {dim, dim, dim, dim};
            const std::vector<uint8_t> dark = shoot(four);
            C lifted;
            for (unsigned i = 0; i < 40; ++i) lifted.brighten(50, 200, true);
            CHECK(lifted.lift >= 1020 && lifted.lift <= 1024);
            lifted.convert(dark.data(), points.data(), out.data());
            CHECK(at(960, 540)[1] >= plain.curve[198] && at(960, 540)[1] <= plain.curve[200] && at(960, 540)[0] == at(960, 540)[2]);
            for (unsigned i = 0; i < 40; ++i) lifted.brighten(100, 200, true);
            CHECK(lifted.lift >= 508 && lifted.lift <= 514);
            for (unsigned i = 0; i < 40; ++i) lifted.brighten(0, 200, true);
            CHECK(lifted.lift >= 1020 && lifted.lift <= 1024);
            for (unsigned i = 0; i < 40; ++i) lifted.brighten(50, 200, false);     // the sensor can still do it itself
            CHECK(lifted.lift >= 256 && lifted.lift <= 258);
        }
        // Too dark to tell: the balance stays.
        const C before = colour;
        colour.balance({3, 10, 2, 0});
        CHECK(colour.redGain == before.redGain && colour.greenGain == before.greenGain && colour.blueGain == before.blueGain);
        // Points at the top are counted, and say nothing about the light's colour.
        const Rgb bright = {959, 959, 959};
        const Rgb all[4] = {bright, bright, bright, bright};
        const a14::CamLevels blown = C::levels(shoot(all).data());
        CHECK(blown.clipped == 1000 && blown.meter == C::kMeterTop && blown.red == 0 && blown.green == 0 && blown.blue == 0);
        // A room by day with a lamp and a window in the picture (a14-usb-61: white walls came out green): the wall's colour decides, the
        // blown-out half does not, and nearly black corners do not either.
        {
            const Rgb daylit = {150, 300, 180}, black = {2, 3, 2};
            const Rgb room[4] = {bright, daylit, black, bright};
            const std::vector<uint8_t> shot = shoot(room);
            const a14::CamLevels seen = C::levels(shot.data());
            CHECK(seen.red == 150 && seen.green == 300 && seen.blue == 180 && seen.clipped >= 480 && seen.clipped <= 520);
            C fresh;
            for (unsigned i = 0; i < 40; ++i) fresh.balance(seen);
            CHECK(fresh.greenGain == 256 && fresh.redGain >= 508 && fresh.redGain <= 512 && fresh.blueGain >= 423 && fresh.blueGain <= 427);
            fresh.convert(shot.data(), points.data(), out.data());
            const uint8_t *w = at(1500, 300);
            CHECK(std::abs(int(w[0]) - int(w[1])) <= 2 && std::abs(int(w[2]) - int(w[1])) <= 2);
            CHECK(at(400, 300)[0] == 255 && at(400, 300)[1] == 255 && at(400, 300)[2] == 255);      // the lamp stays white
        }
        // Stray light: a room whose darkest things read 40 loses 24 of it (three quarters of what is above 8), and black is nearly
        // black again; a white wall keeps its level. Darkest things at 8 or below are left alone: those are dark things.
        {
            const Rgb coat = {40, 40, 40}, paper = {400, 400, 400};
            const Rgb room[4] = {coat, paper, paper, paper};
            const std::vector<uint8_t> shot = shoot(room);
            const a14::CamLevels seen = C::levels(shot.data());
            CHECK(seen.floor == 40);
            C shaded;
            for (unsigned i = 0; i < 40; ++i) shaded.darken(seen);
            CHECK(shaded.shade >= 22 && shaded.shade <= 24);
            shaded.convert(shot.data(), points.data(), out.data());
            CHECK(at(400, 300)[1] <= plain.curve[18] && at(400, 300)[1] < plain.curve[40] && at(1500, 300)[1] >= plain.curve[374]);
            {
                C clean;
                for (unsigned i = 0; i < 40; ++i) clean.darken({0, 0, 0, 0, 240, 8});
                CHECK(clean.shade == 0);
                for (unsigned i = 0; i < 40; ++i) clean.darken({0, 0, 0, 0, 240, 12});
                CHECK(clean.shade >= 2 && clean.shade <= 3);
            }
            // Under warm light the sensor's blue is weak. A grey coat stays grey in the dark, not yellow.
            {
                const Rgb warmCoat = {100, 80, 40}, warmPaper = {800, 640, 320};
                const Rgb warm[4] = {warmCoat, warmPaper, warmPaper, warmPaper};
                const std::vector<uint8_t> lit = shoot(warm);
                const a14::CamLevels now = C::levels(lit.data());
                C under;
                for (unsigned i = 0; i < 40; ++i) { under.balance(now); under.darken(now); }
                CHECK(under.shade >= 38 && under.shade <= 48 && under.blueGain > 600);
                under.convert(lit.data(), points.data(), out.data());
                const uint8_t *c = at(400, 300);
                // Grey but for the little warmth that is left in on purpose: blue was a quarter of green when this went wrong.
                CHECK(c[2] + 3 >= c[1] && c[2] <= c[1] + 24 && c[0] <= c[1] + 1 && c[0] * 10 >= c[1] * 6 && c[1] > 20);
            }
            const Rgb wall[4] = {paper, paper, paper, paper};
            const a14::CamLevels white = C::levels(shoot(wall).data());
            for (unsigned i = 0; i < 40; ++i) shaded.darken(white);
            CHECK(white.floor == 252 && shaded.shade >= 46 && shaded.shade <= 48);
            for (unsigned i = 0; i < 40; ++i) shaded.darken({0, 0, 0, 0, 60, 30});
            CHECK(shaded.shade >= 14 && shaded.shade <= 18);       // a dark room: a quarter of the meter at most
        }
        // Colour grain: a grey wall with noise on every point. The first picture measures it, the second has much less colour in it
        // and is as bright; a picture without noise measures 0 and is left alone; an edge between two colours stays where it is.
        {
            const Rgb grey = {200, 200, 200};
            const Rgb wall[4] = {grey, grey, grey, grey};
            const std::vector<uint8_t> clean = shoot(wall);
            std::vector<uint8_t> noisy = clean;
            uint32_t seed = 12345;
            for (uint32_t y = 0; y < C::kHeight; ++y) {
                for (uint32_t x = 0; x < C::kWidth; ++x) {
                    seed = seed * 1664525 + 1013904223;
                    const uint32_t v = 64 + 200 + (seed >> 24) % 81 - 40;
                    uint8_t *five = noisy.data() + y * C::kStride + x / 4 * 5;
                    five[x & 3] = uint8_t(v >> 2);
                    five[4] = uint8_t((five[4] & ~(3u << (2 * (x & 3)))) | (v & 3) << (2 * (x & 3)));
                }
            }
            const auto colourful = [&] {
                uint64_t sum = 0, lightSum = 0;
                for (uint32_t y = 100; y < 900; y += 3) {
                    for (uint32_t x = 100; x < 1800; x += 3) {
                        const uint8_t *c = at(x, y);
                        sum += std::abs(int(c[0]) - int(c[1])) + std::abs(int(c[2]) - int(c[1]));
                        lightSum += c[1];
                    }
                }
                return std::pair<uint64_t, uint64_t>(sum, lightSum);
            };
            C calm;
            CHECK(calm.convert(clean.data(), points.data(), out.data()) == 0);
            const uint8_t flat[3] = {at(900, 500)[0], at(900, 500)[1], at(900, 500)[2]};
            CHECK(flat[0] == flat[1] && flat[1] == flat[2]);
            const uint32_t measured = calm.convert(noisy.data(), points.data(), out.data());
            const auto before = colourful();
            CHECK(measured >= 6 && measured <= C::kGrainMost);
            calm.grain = measured;
            CHECK(calm.convert(noisy.data(), points.data(), out.data()) == measured);      // the measure does not feed itself
            const auto after = colourful();
            CHECK(after.first * 2 < before.first);
            CHECK(after.second * 100 > before.second * 97 && after.second * 97 < before.second * 100);
            // Red on the left, blue on the right, no noise, and the strongest smoothing: 40 points from the edge nothing has changed,
            // and next to it red is still red and blue still blue, with at most the limit's worth of the other mixed in.
            const Rgb left = {600, 150, 100}, right = {100, 150, 600};
            const Rgb halves[4] = {left, right, left, right};
            const std::vector<uint8_t> edge = shoot(halves);
            C sharp;
            sharp.grain = 1000;     // cut to kGrainMost
            sharp.convert(edge.data(), points.data(), out.data());
            const uint32_t mid = C::kWidth / 2 - C::kLeft;
            for (unsigned i = 0; i < 3; ++i) {
                CHECK(std::abs(int(at(mid - 40, 500)[i]) - int(at(200, 500)[i])) <= 6);
                CHECK(std::abs(int(at(mid + 40, 500)[i]) - int(at(1700, 500)[i])) <= 6);
                CHECK(std::abs(int(at(mid - 4, 500)[i]) - int(at(200, 500)[i])) <= sharp.curve[C::kGrainMost * 10] + 2);     // 5 times the measure, and the colour table doubles a move at most
                CHECK(std::abs(int(at(mid + 3, 500)[i]) - int(at(1700, 500)[i])) <= sharp.curve[C::kGrainMost * 10] + 2);     // 5 times the measure, and the colour table doubles a move at most
            }
            CHECK(at(mid - 4, 500)[2] > at(mid - 4, 500)[0] + 100 && at(mid + 3, 500)[0] > at(mid + 3, 500)[2] + 100);
        }
        // A black coat under warm light, with noise: half of the points are below the black level. The picture of it has no colour
        // (it was purple when values were cut off at black before the gains, a14-usb-70), with and without the colour smoothing.
        {
            std::vector<uint8_t> night(C::kStride * C::kHeight);
            uint32_t seed = 99;
            for (uint32_t y = 0; y < C::kHeight; ++y) {
                for (uint32_t x = 0; x < C::kWidth; ++x) {
                    seed = seed * 1664525 + 1013904223;
                    const uint32_t v = 64 + (!(y & 1) ? (!(x & 1) ? 12 : 8) : (!(x & 1) ? 5 : 12)) + (seed >> 12) % 25 - 12;     // grey once balanced
                    uint8_t *five = night.data() + y * C::kStride + x / 4 * 5;
                    five[x & 3] = uint8_t(v >> 2);
                    five[4] = uint8_t(five[4] | (v & 3) << (2 * (x & 3)));
                }
            }
            // The eye adds up light, not the picture's numbers: the mean is taken of the levels that the numbers stand for.
            uint32_t light[256] = {};
            for (uint32_t v = 0; v <= C::kTopLevel; ++v) light[plain.curve[v]] = v;
            for (unsigned i = 1; i < 256; ++i) if (!light[i]) light[i] = light[i - 1];
            C warm;
            warm.redGain = 600;     // no warmth is left in this way round, so grey is the right answer
            warm.blueGain = 380;
            warm.lift = 512;
            for (unsigned round = 0; round < 2; ++round) {
                const uint32_t grain = warm.grain;
                warm.grain = warm.convert(night.data(), points.data(), out.data());
                uint64_t sum[3] = {};
                uint32_t count = 0;
                for (uint32_t y = 100; y < 900; y += 3) {
                    for (uint32_t x = 100; x < 1800; x += 3, ++count) {
                        for (unsigned i = 0; i < 3; ++i) sum[i] += light[at(x, y)[i]];
                    }
                }
                const int blue = int(sum[0] / count), green = int(sum[1] / count), red = int(sum[2] / count);
                CHECK(green > 10 && std::abs(blue - green) <= (grain ? 4 : 30) && std::abs(red - green) <= (grain ? 4 : 30));
            }
        }
        // Brightness grain: eight pictures of the same grey wall with fresh noise each. With the picture before kept, the last one has
        // less than half of the grain, and is as bright. Then the wall gets much brighter at once: the picture follows to within the
        // limit, and without the picture before nothing changes at all.
        {
            const auto wallAt = [&](uint32_t level, uint32_t seed) {
                std::vector<uint8_t> shot(C::kStride * C::kHeight);
                for (uint32_t y = 0; y < C::kHeight; ++y) {
                    for (uint32_t x = 0; x < C::kWidth; ++x) {
                        seed = seed * 1664525 + 1013904223;
                        const uint32_t v = 64 + level + (seed >> 12) % 41 - 20;
                        uint8_t *five = shot.data() + y * C::kStride + x / 4 * 5;
                        five[x & 3] = uint8_t(v >> 2);
                        five[4] = uint8_t(five[4] | (v & 3) << (2 * (x & 3)));
                    }
                }
                return shot;
            };
            const auto rough = [&] {
                uint64_t sum = 0, lightSum = 0;
                for (uint32_t y = 100; y < 900; y += 3) {
                    for (uint32_t x = 100; x < 1800; x += 3) {
                        sum += std::abs(int(at(x, y)[1]) - int(at(x + 1, y)[1]));
                        lightSum += at(x, y)[1];
                    }
                }
                return std::pair<uint64_t, uint64_t>(sum, lightSum);
            };
            std::vector<int16_t> past(C::kPastBytes / 2);
            C still, plainOne;
            for (uint32_t k = 0; k < 8; ++k) {
                const std::vector<uint8_t> shot = wallAt(200, 1000 + k);
                still.grain = still.convert(shot.data(), points.data(), out.data(), past.data());
                if (k == 7) {
                    const auto with = rough();
                    plainOne.grain = still.grain;
                    plainOne.convert(shot.data(), points.data(), out.data());
                    const auto without = rough();
                    CHECK(still.grain >= 2 && with.first * 2 < without.first);
                    CHECK(with.second * 100 > without.second * 98 && with.second * 98 < without.second * 100);
                }
            }
            const std::vector<uint8_t> bright = wallAt(700, 5);
            const uint32_t limit = still.grain * 5 / 2 + (700 * still.grain >> 7);
            still.convert(bright.data(), points.data(), out.data(), past.data());
            uint64_t sum = 0;
            for (uint32_t x = 100; x < 1800; ++x) sum += at(x, 500)[1];
            CHECK(sum / 1700 >= plain.curve[700 - limit - 12] && sum / 1700 <= plain.curve[700]);
        }
        // The meter counts the middle four times: a dark face in front of a bright room reads darker than the plain mean.
        {
            std::vector<uint8_t> shot = shoot(all);
            const auto put = [&](uint32_t x, uint32_t y, uint32_t v) {
                uint8_t *five = shot.data() + y * C::kStride + x / 4 * 5;
                five[x & 3] = uint8_t(v >> 2);
                five[4] = uint8_t((five[4] & ~(3u << (2 * (x & 3)))) | (v & 3) << (2 * (x & 3)));
            };
            for (uint32_t y = C::kTop + 270; y < C::kTop + 810; ++y) for (uint32_t x = C::kLeft + 480; x < C::kLeft + 1440; ++x) put(x, y, 64 + 100);
            const a14::CamLevels face = C::levels(shot.data());
            // A quarter of the area at 100, the rest at 959: the plain mean is 744. With the middle eight times (8 of 11 parts) and the
            // bright rest counted as 320 it is 160, below the aim, so the exposure goes up for the face.
            CHECK(face.meter >= 150 && face.meter <= 170 && face.green == 100);
        }
    }
}

int main()
{
    testPhy();
    testClocks();
    testPower();
    testBus();
    testPictures();
    testStream();
    testExposure();
    testColour();
    std::puts("a14-camera PASS");
    return 0;
}
