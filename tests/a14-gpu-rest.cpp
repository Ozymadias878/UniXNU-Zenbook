// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -I package/yoga-usb tests/a14-gpu-rest.cpp -o /tmp/a14-gpu-rest && /tmp/a14-gpu-rest
#include "A14GpuRest.h"
#include "A14GpuClock.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
using namespace a14;

struct Model {
    using Rest = GpuRest<Model>;
    std::string steps;
    bool on = true, busy = false, halts = true, obeys = true, held = false, released = false, counts = true, stuck = false;
    unsigned waits = 0, lag = 7;
    uint32_t read(uint32_t reg) {
        if (reg == Rest::kPower) return on ? 0 : 3;
        CHECK(reg == Rest::kBusy);
        return on ? Rest::kBusyBit : 0;
    }
    void write(uint32_t reg, uint32_t value) {
        CHECK(!held);                                           // nothing after the hold
        if (reg == Rest::kCounter) { CHECK(!value); counts = false; }
        else if (reg == Rest::kToGmu) { CHECK(value == Rest::kRelease); released = true; steps += 'r'; }
        else if (reg == Rest::kHold) { held = value; steps += 'h'; }
        else if (reg == Rest::kFence) steps += 'f';
        else { CHECK(reg == Rest::kBusHalt || reg == Rest::kOuterHalt); CHECK(!value); steps += 'u'; }
    }
    void delay(uint32_t) { if (steps.find('s') != std::string::npos && obeys && !stuck && ++waits == lag) on = false; }
    bool idle() { return !busy; }
    bool halt() { steps += 'b'; return halts; }
    int slumber() { CHECK(released && !counts); steps += 's'; return obeys ? 0 : -4; }
};
// The GMU's side of the letters.
struct Mail {
    mutable std::vector<uint32_t> memory = std::vector<uint32_t>(4096);
    mutable std::vector<uint32_t> asked;
    uint32_t read(uint32_t at) const { return memory[at / 4]; }
    void write(uint32_t at, uint32_t value) const { memory[at / 4] = value; }
    void pause(uint32_t) const {}
    void ring() const {
        using M = GmuMail<const Mail>;
        const uint32_t from = memory[(M::kOut + M::kRead) / 4], to = memory[(M::kOut + M::kWrite) / 4];
        asked.assign(memory.begin() + M::kOutWords / 4 + from, memory.begin() + M::kOutWords / 4 + to);
        memory[(M::kOut + M::kRead) / 4] = to;
        const uint32_t in = memory[(M::kIn + M::kWrite) / 4];
        memory[M::kInWords / 4 + in] = 3 << 8;
        memory[M::kInWords / 4 + in + 1] = asked[0];
        memory[M::kInWords / 4 + in + 2] = 0;
        memory[(M::kIn + M::kWrite) / 4] = in + 4;
    }
};

int main() {
    using Rest = GpuRest<Model>;
    { Model m; CHECK(Rest{m}.off() == Rest::Off && m.steps == "brsfh" && !m.on); }
    { Model m; m.busy = true; CHECK(Rest{m}.off() == Rest::Busy && m.steps.empty() && m.counts); }
    { Model m; m.on = false; CHECK(Rest{m}.off() == Rest::Busy && m.steps.empty()); }
    { Model m; m.halts = false; CHECK(Rest{m}.off() == Rest::NoHalt && m.steps == "buu" && m.on && m.counts); }
    { Model m; m.obeys = false; CHECK(Rest{m}.off() == Rest::NoSlumber && m.held); }
    { Model m; m.stuck = true; CHECK(Rest{m}.off() == Rest::StillOn && m.held); }
    const Mail post;
    GmuMail<const Mail> mail{post};
    CHECK(!mail.slumber() && post.asked[0] >> 8 == ((0x801u << 12) | 3) && (post.asked[0] & 255) == 33 && !post.asked[1] && !post.asked[2]);
    CHECK(!mail.vote(5) && (post.asked[0] & 0xffff) == (4 << 8 | 30) && post.asked[1] == 1 && post.asked[2] == 5 && post.asked[3] == 5);
    std::puts("a14-gpu-rest: PASS");
}
