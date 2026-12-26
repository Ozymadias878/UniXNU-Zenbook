// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14UsbTune.h against models of the controller:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-usb-tune.cpp -o /tmp/a14-usb-tune && /tmp/a14-usb-tune
#include "A14UsbTune.h"
#include <cassert>
#include <cstdio>
#include <functional>
#include <map>
#include <string>

struct Model {
    std::map<uint32_t, uint32_t> regs{{0xc100, 0x22220000}, {0xc104, 0x300}, {0xc10c, 1u << 29}, {0xc11c, 1u << 17}, {0xc2c0, 1u << 17}};
    std::function<uint32_t(Model &)> time;                  // us per 64 KB, 0 = the drive stops
    std::function<void()> restarting;
    bool voted = false, clocked = false;
    std::string log;
    uint32_t core(uint32_t reg) { return regs[reg]; }
    void core(uint32_t reg, uint32_t value) { regs[reg] = value; }
    bool read(uint32_t kilobytes, uint32_t &us) {
        us = time(*this);
        if (!us) { restarting(); us = 2000000; return true; }       // as after a restart that worked
        us = us * kilobytes / 64;
        return true;
    }
    bool vote() { return voted = true; }
    bool clock() { return clocked = true; }
    template<class... T> void say(const char *format, T... values) {
        char line[400];
        const int n = snprintf(line, sizeof(line), format, values...);
        assert(n > 0 && n < int(sizeof(line)));
        log += line;
    }
};

static Model run(std::function<uint32_t(Model &)> time)
{
    Model m;
    m.time = std::move(time);
    A14UsbTune::Tuner<Model> tuner{m};
    m.restarting = [&] { tuner.restarting(); };
    tuner.run();
    m.restarting = nullptr;
    return m;
}

int main()
{
    const Model fresh;
    // Nothing helps: every register as before.
    Model m = run([](Model &) { return 2000u; });
    assert(m.voted && m.clocked && m.regs[0xc100] == 0x22220000 && m.regs[0xc104] == 0x300 && m.regs[0xc10c] == 1u << 29 &&
           m.regs[0xc11c] == 1u << 17 && m.regs[0xc2c0] == 1u << 17);
    assert(m.log.find("32 MB/s at first, 32 MB/s now") != std::string::npos);
    // Two settings help, one makes it worse.
    m = run([](Model &x) { return (x.regs[0xc100] & 0xe ? 900u : 2000u) - (x.regs[0xc104] & 0xf00 ? (x.regs[0xc104] == 0xf00 ? 400 : 0) : 0) +
                                  (x.regs[0xc11c] & 1u << 17 ? 0 : 300); });
    assert(m.regs[0xc100] == 0x2222000e && m.regs[0xc104] == 0xf00 && m.regs[0xc11c] == 1u << 17);
    assert(m.log.find("32 MB/s at first, 131 MB/s now") != std::string::npos);
    // The drive stops at the second step: all back, and nothing else is tried.
    m = run([](Model &x) { return x.regs[0xc104] == 0xf00 ? 0u : x.regs[0xc100] & 0xe ? 900u : 2000u; });
    for (auto &[reg, value] : fresh.regs) assert(m.regs[reg] == value);
    assert(m.log.find("the drive stopped") != std::string::npos && m.log.find("no receive limit") == std::string::npos);
    // It stops in the first measurement.
    m = run([](Model &) { return 0u; });
    assert(!m.voted);
    puts("PASS: keeps what helps, puts back what does not, and everything after a restart");
}
