// SPDX-License-Identifier: GPL-2.0-only
// Runs A14HdmiLink.h against a model of the display controller's fourth DisplayPort, its PHY and a screen, which insists on clocks in the
// right order and stops at any write to what belongs to the laptop's own panel.
// g++ -std=c++20 -Wall -Wextra -I package/a14-hdmi tests/a14-hdmi.cpp -o /tmp/a14-hdmi && /tmp/a14-hdmi
#include "A14HdmiLink.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
using namespace a14;

struct Laptop {
    std::map<uint32_t, uint32_t> reg;
    std::string wrong;
    uint64_t us = 0, streamSince = 0;
    // The screen
    std::vector<uint8_t> edid;
    uint8_t dpcd[0x700] = {}, wantOrder = 0xe4, wantLevel = 0, segment = 0, offset = 0;
    uint32_t mostRate = 810000;
    bool present = true, quiet = false, noPll = false;
    unsigned defers = 0, busy = 0;
    // The two wires
    std::vector<uint8_t> out, in;
    size_t place = 0;

    static constexpr uint32_t dp = kHdmiDp, phy = kHdmiPhy, clk = kHdmiClocks, m = kHdmiMdss, gcc = kHdmiGcc;
    Laptop() {
        reg[gcc + 0xa3024] = 1;
        reg[clk + 0x9000] = 1u << 31;
        reg[m + SHENG_DPU_VIG0 + 0x48] = 0x87;
        for (uint32_t c : {0x8080u, 0x8084u, 0x8078u, 0x8090u}) reg[clk + c] = 1u << 31;
        const uint8_t head[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0};
        memcpy(dpcd, head, 16);
        dpcd[0x200] = 1;
    }
    bool power() { return !(reg[gcc + 0xa3024] & 1); }
    bool aux() { return power() && reg[gcc + 0xa2060] & 1 && !(reg[gcc + 0xa3000] & 1) && !(reg[gcc + 0xa3010] & 1); }
    bool pll() { return aux() && reg[phy + 0x2000 + 0x118] == 0x20 && reg[phy + 0x2200 + 0x18] & 0x40 && !noPll; }
    bool linkClock() { return pll() && reg[clk + 0x8080] & 1 && reg[clk + 0x8084] & 1; }
    bool pixels() { return linkClock() && reg[clk + 0x8078] & 1; }
    uint32_t rate() {                                       // from the values of the PLL itself
        switch (reg[phy + 0x2000 + 0x88] << 8 | reg[phy + 0x2000 + 0x80]) { case 0x3437: return 162000; case 0x3407: return 270000; case 0x460f: return 540000; case 0x3417: return 810000; }
        return 0;
    }
    void bad(const char *what, uint32_t at) { if (wrong.empty()) { char s[80]; snprintf(s, sizeof s, "%s at %x", what, at); wrong = s; } }
    static bool within(uint32_t at, uint32_t start, uint32_t bytes) { return at - start < bytes; }

    void touch(uint32_t at, bool write) {
        if (within(at, phy, 0x3000)) {
            if (!aux()) bad("PHY without power or clock", at);
        } else if (within(at, dp, 0x2000)) {
            if (!(reg[clk + 0x8090] & 1)) bad("controller without its clock", at);
            if (at >= dp + 0x1000 && !(reg[clk + 0x8078] & 1)) bad("stream without pixels", at);
        } else if (within(at, m, 0x100000)) {
            if (!write) return;                             // the panel's settings may be looked at
            for (uint32_t own : {SHENG_DPU_CTL1, SHENG_DPU_DMA4, SHENG_DPU_DMA5, SHENG_DPU_LM4, SHENG_DPU_LM5, 0x3b000u, SHENG_DPU_PP4, SHENG_DPU_PP5, SHENG_DPU_MERGE3D2})
                if (within(at, m + own, 0x400)) return;
            bad("the panel's display controller", at);
        } else if (within(at, clk, 0x20000)) {
            if (!write) return;
            for (uint32_t own : {0x823cu, 0x8240u, 0x8080u, 0x8084u, 0x8258u, 0x825cu, 0x8260u, 0x8264u, 0x8268u, 0x8078u, 0x8288u, 0x828cu, 0x8090u}) if (at == clk + own) return;
            bad("another display clock", at);
        } else if (within(at, gcc, 0x200000)) {
            if (!write) return;
            for (uint32_t own : {0xa3024u, 0xa3000u, 0xa3010u, 0xa2074u, 0xa2078u, 0xa2060u, 0xa2064u, 0xa2068u, 0x110d8u}) if (at == gcc + own) return;
            bad("another clock", at);
        } else if (write ? at != kHdmiTcsr + 0x15124 : at != kHdmiTcsr + 0x15124 && at != kHdmiTlmm + 0x1000 * 126 + 4) bad("elsewhere", at);
    }
    uint32_t read(uint32_t at) {
        touch(at, false);
        uint32_t value = reg[at];
        if (at == gcc + 0xa3028) return power() ? 1u << 16 : 0;
        if (at == kHdmiTlmm + 0x1000 * 126 + 4) return present;
        for (uint32_t c : {0xa2060u, 0xa2064u}) if (at == gcc + c) return value & 1 ? 1 : 1u << 31;
        if (at == clk + 0x8080 || at == clk + 0x8084) return value & 1 && pll() ? 1 : 1u << 31 | (value & 1);
        if (at == clk + 0x8078) return value & 1 && linkClock() ? 1 : 1u << 31 | (value & 1);
        if (at == clk + 0x8090) return value & 1 ? 1 : 1u << 31;
        if (at == phy + 0x21f8) return pll();
        if (at == phy + 0x21d0) return pll() ? 3 : 0;
        if (at == phy + 0x2200 + 0xe4) return pll() && (reg[phy + 0x2200 + 0x10] & 0x19) == 0x19 ? 3 : 0;
        if (at == dp + 0x234) {
            if (!(value >> 31)) return 0;
            const size_t i = place++;
            return i ? (i <= in.size() ? uint32_t(in[i - 1]) << 8 : 0) : 0xff00;    // the first is not yet the answer
        }
        if (at == dp + 0x440) {
            const uint32_t s = reg[dp + 0x404];
            uint32_t ready = linkClock() ? (s & 15) << 3 : 0;
            if (s & 0x80 && pixels() && (reg[dp + 0x1010] & 0x101) == 0x100 && reg[m + 0x3b000] & 1 && reg[dp + 0x400] & 1) ready |= 1;
            return ready;
        }
        return value;
    }
    void write(uint32_t at, uint32_t value) {
        touch(at, true);
        if (at == gcc + 0xa2074 || at == clk + 0x823c || at == clk + 0x8258 || at == clk + 0x8288) value &= ~1u;
        if (at == dp + 0x20) { reg[at] &= ~(value >> 1 & SHENG_DP_INTR_AUX_ALL); return; }
        if (at == dp + 0x234) {
            if (value & 1 && value >> 31 && value == (1u << 31 | 1)) { place = 0; reg[at] = value; return; }
            if (value >> 31) out.clear();
            out.push_back(uint8_t(value >> 8));
            return;
        }
        reg[at] = value;
        if (at == dp + 0x238 && value & 0x200) talk(value);
    }
    void answer(uint32_t bits) { reg[dp + 0x20] |= bits; }
    void talk(uint32_t control) {
        CHECK(out.size() >= 4);
        if (!present || quiet || !(reg[dp + 0x230] & 1)) return;
        const bool i2c = control & 0x100, reading = out[0] & 0x10;
        const uint32_t address = uint32_t(out[0] & 15) << 16 | uint32_t(out[1]) << 8 | out[2], bytes = out[3] + 1u;
        CHECK(bytes <= 16 && out.size() == 4 + (reading ? 0 : bytes));
        if (busy) { --busy; answer(i2c ? SHENG_DP_INTR_I2C_DEFER : SHENG_DP_INTR_NACK_DEFER); return; }
        in.assign(bytes, 0);
        if (i2c) {
            if (address == 0x30 && !reading) segment = out[4];
            else if (address == 0x50 && !reading) offset = out[4];
            else if (address == 0x50) {
                for (uint32_t i = 0; i < bytes; ++i) { const size_t p = segment * 256u + offset++; in[i] = p < edid.size() ? edid[p] : 0xff; }
                if (!(control & 0x800)) segment = 0;
            } else { answer(SHENG_DP_INTR_I2C_NACK); return; }
        } else for (uint32_t i = 0; i < bytes; ++i) {
            CHECK(address + i < sizeof dpcd);
            if (!reading) dpcd[address + i] = out[4 + i];
            else in[i] = address + i >= 0x202 && address + i < 0x208 ? status(address + i - 0x202) : dpcd[address + i];
        }
        answer(SHENG_DP_INTR_AUX_DONE);
    }
    // What the screen makes of the lanes.
    uint8_t status(unsigned i) {
        const unsigned lanes = dpcd[0x101] & 15, wanted = dpcd[0x102] & 15;
        const uint32_t now = rate(), state = reg[dp + 0x404];
        const bool heard = linkClock() && now && sheng_dp_khz_to_bw_code(now) == dpcd[0x100] && now <= mostRate && reg[dp + 0x438] == wantOrder &&
                           (reg[phy + 0x400 + 0x48] & 0x15) == 0x15 && lanes == (reg[dp + 0x408] >> 4 & 3) + 1;
        bool level = true;
        for (unsigned l = 0; l < lanes; ++l) level = level && (dpcd[0x103 + l] & 3) == wantLevel;
        const bool sends = !wanted || (wanted == 1 && state & 1) || (wanted == 7 && state & 8) || (wanted == 3 && state & 4) || (wanted == 2 && state & 2);
        const bool clock = heard && level && sends, even = clock && wanted != 1;
        const uint8_t one = (clock ? 1 : 0) | (even ? 6 : 0);
        if (i < 2) return uint8_t((lanes > 2 * i ? one : 0) | (lanes > 2 * i + 1 ? one << 4 : 0));
        if (i == 2) return even;
        if (i == 4 || i == 5) return uint8_t(wantLevel * 0x11);
        return 0;
    }
    void sleep(unsigned ms) { us += ms * 1000; }
    void delay(unsigned n) { us += n; }
};

static void timing(uint8_t *d, uint32_t clock, uint32_t w, uint32_t wb, uint32_t h, uint32_t hb, uint32_t hfp, uint32_t hs, uint32_t vfp, uint32_t vs)
{
    const uint8_t v[18] = {uint8_t(clock / 10), uint8_t(clock / 10 >> 8), uint8_t(w), uint8_t(wb), uint8_t((w >> 8) << 4 | wb >> 8), uint8_t(h), uint8_t(hb),
                           uint8_t((h >> 8) << 4 | hb >> 8), uint8_t(hfp), uint8_t(hs), uint8_t((vfp & 15) << 4 | (vs & 15)),
                           uint8_t((hfp >> 8) << 6 | (hs >> 8) << 4 | (vfp >> 4) << 2 | vs >> 4), 0, 0, 0, 0, 0, 0x1e};
    memcpy(d, v, 18);
}
static void sum(std::vector<uint8_t> &e) {
    for (size_t b = 0; b < e.size(); b += 128) { uint8_t s = 0; for (int i = 0; i < 127; ++i) s += e[b + i]; e[b + 127] = uint8_t(-s); }
}
static std::vector<uint8_t> screen(bool fourK)
{
    std::vector<uint8_t> e(fourK ? 256 : 128);
    const uint8_t head[12] = {0, 255, 255, 255, 255, 255, 255, 0, 0x10, 0xac, 0x34, 0x12};
    memcpy(e.data(), head, 12);
    e[21] = 60; e[22] = 34;
    const uint8_t name[18] = {0, 0, 0, 0xfc, 0, 'T', 'e', 's', 't', '\n', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    memcpy(e.data() + 72, name, 18);
    if (fourK) {
        timing(e.data() + 54, 594000, 3840, 560, 2160, 90, 176, 88, 8, 10);
        e[126] = 1;
        uint8_t *x = e.data() + 128;
        x[0] = 2; x[1] = 3; x[2] = 4;
        timing(x + 4, 297000, 3840, 560, 2160, 90, 176, 88, 8, 10);
        timing(x + 22, 241500, 2560, 160, 1440, 41, 48, 32, 3, 5);
        timing(x + 40, 148500, 1920, 280, 1080, 45, 88, 44, 4, 5);
    } else timing(e.data() + 54, 148500, 1920, 280, 1080, 45, 88, 44, 4, 5);
    sum(e);
    return e;
}

static ShengDpTiming choose(HdmiLink<Laptop> &link)
{
    ShengDpTiming modes[SHENG_DP_MAX_MODES];
    unsigned best = 0;
    const unsigned n = hdmiModes(link.state.info, link.state.caps, modes, best);
    CHECK(n && best < n);
    return modes[best];
}
#define FINE(l) do { if (!(l).wrong.empty()) printf("%s\n", (l).wrong.c_str()); CHECK((l).wrong.empty()); } while (0)

int main()
{
    {
        Laptop l;
        l.edid = screen(false);
        l.busy = 3;
        HdmiLink<Laptop> link(l);
        CHECK(link.plugged() && link.start() == kHdmiDone);
        FINE(l);
        CHECK(link.ask() == kHdmiDone && link.state.edidBytes == 128 && !strcmp(link.state.info.name, "Test"));
        const ShengDpTiming mode = choose(link);
        CHECK(mode.h_active == 1920 && mode.refresh_hz == 60);
        CHECK(link.link(mode) == kHdmiDone && link.state.rate == 162000 && link.state.lanes == 4 && link.alive());
        CHECK(!(l.dpcd[0x102] & 15));
        FINE(l);
        CHECK(link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
        FINE(l);
        const uint32_t out = kHdmiMdss + 0x3b000;
        CHECK(l.reg[out + 0x0c] == 1100 * 1125 && l.reg[out + 0x08] == (1100u << 16 | 22) && l.reg[out] == 1);
        // half of the pixel clock out of the PHY's 810 MHz
        const uint32_t pm = l.reg[kHdmiClocks + 0x8260], pn = (~l.reg[kHdmiClocks + 0x8264] & 0xffff) + pm;
        CHECK(pm && uint64_t(810000) * pm / pn == 74250);
        CHECK(l.reg[kHdmiDp + 0x41c] == (1125u << 16 | 2200) && l.reg[kHdmiDp + 0x428] == (1080u << 16 | 1920) && l.reg[kHdmiDp + 0x420] == (41u << 16 | 192));
        CHECK(l.reg[kHdmiDp + 0x438] == 0xe4);
        CHECK(link.waiting());
        l.reg[kHdmiMdss + SHENG_DPU_CTL1 + 0x18] = 0;
        CHECK(!link.waiting());
        link.flip(0xa0000000, 7680, false);
        CHECK(l.reg[kHdmiMdss + SHENG_DPU_DMA4 + 0x14] == 0xa0000000 && l.reg[kHdmiMdss + SHENG_DPU_DMA4 + 0x24] == 7680 && link.waiting());
        // Another size on the same screen, and a screen that comes back.
        link.linkOff();
        CHECK(!link.alive() && !l.reg[out]);
        CHECK(link.link(mode) == kHdmiDone && link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
        link.stop();
        for (uint32_t c : {0x8080u, 0x8084u, 0x8078u, 0x8090u}) CHECK(!(l.reg[kHdmiClocks + c] & 1));
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone && link.link(mode) == kHdmiDone && link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
        FINE(l);
    }
    {
        // 4K: 60 pictures a second are too many for now, so 1440p, and 30 when asked for, on two halves.
        Laptop l;
        l.edid = screen(true);
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone && link.state.edidBytes == 256 && link.state.info.mode_count == 4);
        ShengDpTiming mode = choose(link);
        CHECK(mode.h_active == 2560 && mode.v_active == 1440);
        for (const ShengDpTiming &m : link.state.info.modes) if (m.h_active == 3840 && m.refresh_hz == 30) mode = m;
        CHECK(mode.h_active == 3840 && link.link(mode) == kHdmiDone && link.state.rate == 270000);
        CHECK(link.show(mode, 0x90000000, 15360, false) == kHdmiDone);
        CHECK(link.state.plan.dual_lm && l.reg[kHdmiMdss + SHENG_DPU_DMA5 + 0x08] == 1920 && l.reg[kHdmiMdss + SHENG_DPU_MERGE3D2 + 4] == 3);
        CHECK(l.reg[kHdmiMdss + SHENG_DPU_DMA5 + 0x14] == 0x90000000);
        FINE(l);
    }
    for (uint8_t level = 0; level < 3; ++level) {
        // Lanes the other way round, a stronger signal, and a link that does not manage the slowest rate that would do.
        Laptop l;
        l.edid = screen(false);
        l.wantOrder = 0x1b;
        l.wantLevel = level;
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone);
        CHECK(link.link(choose(link)) == kHdmiDone && l.reg[kHdmiDp + 0x438] == 0x1b && link.state.order == 0x1b);
        FINE(l);
    }
    {
        Laptop l;       // nobody there
        l.quiet = true;
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiNoAnswer && link.state.auxErrors >= 12);
        CHECK(l.us < 3000000);
        link.stop();
        FINE(l);
    }
    {
        Laptop l;       // a chip that answers without a screen behind it
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiNoPicture);
        FINE(l);
    }
    {
        Laptop l;       // no clock out of the PHY: nothing that needs it may be touched
        l.edid = screen(false);
        l.noPll = true;
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone && link.link(choose(link)) == kHdmiNoPll);
        CHECK(link.show(choose(link), 0x90000000, 7680, true) == kHdmiBadMode);
        link.stop();
        FINE(l);
    }
    {
        Laptop l;       // the panel is off, and the display controller with it
        l.reg[kHdmiClocks + 0x9000] = 0;
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiNoDisplayPower);
        FINE(l);
    }
    puts("a14-hdmi: PASS");
}
