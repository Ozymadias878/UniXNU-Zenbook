// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14DpAux.h against a model of the controller and the panel:
//   g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-backlight.cpp -o /tmp/a14-backlight && /tmp/a14-backlight
#include "A14DpAux.h"
#include <cassert>
#include <cstdio>
#include <vector>

struct Model {
    uint8_t dpcd[0x1000] = {};
    std::vector<uint8_t> fifo;
    uint32_t intr = 0x7 << 2, trans = 0, control = 0, readAt = 0;
    unsigned defers = 0, timeouts = 0, resets = 0, writes = 0, waited = 0;
    bool reading = false, dead = false, broken = false;
    std::vector<uint32_t> order;   // addresses written

    bool faulted() const { return broken; }
    void delay(unsigned us) { waited += us; }
    uint32_t read(uint32_t reg) {
        if (reg == 0x20) return intr;
        if (reg == 0x230) return control;
        if (reg == 0x238) return trans;
        if (reg == 0x234) {
            assert(reading);
            const uint32_t at = readAt++;
            return at ? (at - 1) << 16 | uint32_t(fifo.at(at - 1)) << 8 : 0xff00;
        }
        return 0;
    }
    void write(uint32_t reg, uint32_t value) {
        if (reg == 0x20) {
            assert((value >> 2 & 0x9249249 & ~1u) == (intr >> 2 & 0x9249249 & ~1u));   // the interrupt enables stay as they were
            intr &= ~(value >> 1 & 0x9249249);
        } else if (reg == 0x230) { if ((value & 2) && !(control & 2)) ++resets; control = value; }
        else if (reg == 0x234) {
            if (value & 1) { readAt = 0; reading = true; return; }
            if (value >> 31) { fifo.clear(); reading = false; }
            fifo.push_back(uint8_t(value >> 8));
        } else if (reg == 0x238) {
            trans = value;
            if (value & 1u << 9) go();
        }
    }
    void go() {
        assert(control & 1);
        assert(fifo.size() >= 4);
        if (dead) return;
        if (timeouts) { --timeouts; intr |= 1u << 9; return; }
        if (defers) { --defers; intr |= 1u << 12 | 1u << 3; return; }
        const uint32_t address = uint32_t(fifo[0] & 0xf) << 16 | fifo[1] << 8 | fifo[2], count = fifo[3] + 1u;
        assert(address + count <= sizeof dpcd && count <= 16);
        if (fifo[0] & 0x10) { assert(fifo.size() == 4); fifo.assign(dpcd + address, dpcd + address + count); }
        else {
            assert(fifo.size() == 4 + count);
            for (uint32_t i = 0; i < count; ++i) dpcd[address + i] = fifo[4 + i];
            order.push_back(address);
            ++writes;
        }
        intr |= 1u << 3;
    }
    uint32_t level() const { return uint32_t(dpcd[0x722]) << 8 | dpcd[0x723]; }
};

static Model panel()
{
    Model m;
    m.dpcd[0x700] = 4; m.dpcd[0x701] = 5; m.dpcd[0x702] = 6;
    m.dpcd[0x724] = 11; m.dpcd[0x725] = 8; m.dpcd[0x726] = 16;
    return m;
}

int main()
{
    using namespace a14;
    {
        Model m = panel();
        DpAux<Model> aux(m);
        aux.prepare();
        PanelBrightness<Model> b(aux);
        assert(b.open() && b.most == 2047 && b.level == 2047 && !m.writes);   // opening only reads
        assert(b.set(700) && m.level() == 700 && m.dpcd[0x721] == 2 && m.dpcd[0x720] == 1);
        assert(m.order[0] == 0x722 && m.order[1] == 0x721);                   // the level before the mode
        const unsigned before = m.writes;
        assert(b.set(5000) && m.level() == 2047 && m.writes == before + 1);
        // A second start finds the level.
        PanelBrightness<Model> again(aux);
        assert(again.open() && again.level == 2047);
    }
    {   // one byte only, a bit count below the least, and a mode with luminance control and other bits
        Model m = panel();
        m.dpcd[0x702] = 2; m.dpcd[0x724] = 0; m.dpcd[0x726] = 8; m.dpcd[0x721] = 0x90; m.dpcd[0x722] = 9;
        DpAux<Model> aux(m);
        aux.prepare();
        PanelBrightness<Model> b(aux);
        assert(b.open() && b.most == 255 && b.level == 255);
        assert(b.set(77) && m.dpcd[0x722] == 77 && m.dpcd[0x723] == 0 && m.dpcd[0x721] == 0x12);
    }
    {   // busy, then a timeout, then fine
        Model m = panel();
        DpAux<Model> aux(m);
        aux.prepare();
        PanelBrightness<Model> b(aux);
        assert(b.open());
        m.defers = 3;
        assert(b.set(10) && m.level() == 10 && !m.resets && aux.failures == 3);
        m.timeouts = 1;
        assert(b.set(11) && m.level() == 11 && m.resets == 1);
    }
    {   // no answer, a broken register, no brightness register
        Model m = panel();
        m.dead = true;
        DpAux<Model> aux(m);
        aux.prepare();
        PanelBrightness<Model> b(aux);
        assert(!b.open() && !b.set(5) && m.waited < 60000 && !m.writes);
        Model f = panel();
        f.broken = true;
        DpAux<Model> second(f);
        PanelBrightness<Model> c(second);
        assert(!c.open() && !f.writes);
        Model n = panel();
        n.dpcd[0x702] = 1;
        DpAux<Model> third(n);
        third.prepare();
        PanelBrightness<Model> d(third);
        assert(!d.open() && !n.writes);
    }
    for (uint32_t most : {255u, 1023u, 2047u, 4095u, 65535u}) {
        assert(Nits::toLevel(0, most) == Nits::leastLevel(most) && Nits::toLevel(-5, most) >= 1);
        assert(Nits::toLevel(INT32_MAX, most) == most && Nits::toLevel(int32_t(Nits::kMost << 16), most) == most);
        uint32_t last = 0;
        for (int32_t v : Nits::kTable) { const uint32_t l = Nits::toLevel(v, most); assert(l > last || most == 255); assert(l >= last); last = l; }
        assert(last == most && Nits::milli(most, most) == Nits::kMost * 1000);
    }
    puts("a14-backlight: PASS");
}
