// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-camera: the clocks against a model of the clock controller that objects to a wrong order and to a clock on a PLL
// that does not run;
// the control bus against a model of its queues with a sensor behind it; and the rule that the sensor never has power without its light.
//   g++ -std=c++20 -fsanitize=address,undefined -I package/a14-camera tests/a14-camera.cpp -o /tmp/a14-camera && /tmp/a14-camera
#include "A14CamClock.h"
#include "A14CamPhy.h"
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

// ---- The lanes' receiver: its reset and version ----

struct PhyModel {
    std::map<uint32_t, uint32_t> regs;
    bool dead = false, wasReset = false;
    uint64_t now = 0, resetAt = 0;
    uint32_t read(uint32_t reg) {
        if (dead) return ~0u;
        if (reg >= 0x10b0 + 4 * 12 && reg < 0x10b0 + 4 * 16) return regs[0x1018] == 2 ? 0x20010201u >> (8 * ((reg - 0x10b0) / 4 - 12)) & 0xff : 0;
        CHECK(!"read of an unknown receiver register");
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK(!dead && (reg == 0x1000 || reg == 0x1018));
        if (reg == 0x1000 && value == 1) resetAt = now;
        if (reg == 0x1000 && value == 0 && regs[0x1000] == 1) { CHECK(now - resetAt >= 5); wasReset = true; }
        regs[reg] = value;
    }
    void sleep(unsigned ms) { now += ms; }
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
}

int main()
{
    testPhy();
    testClocks();
    testPower();
    testBus();
    std::puts("a14-camera PASS");
    return 0;
}
