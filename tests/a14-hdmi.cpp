// SPDX-License-Identifier: GPL-2.0-only
// Runs A14HdmiLink.h against a model of the display controller's fourth DisplayPort, its PHY and a screen, which insists on clocks in the
// right order and stops at any write to what belongs to the laptop's own panel.
// g++ -std=c++20 -Wall -Wextra -I package/a14-hdmi -I package/yoga-usb tests/a14-hdmi.cpp -o /tmp/a14-hdmi && /tmp/a14-hdmi
#include "A14HdmiLink.h"
#include "A14Scale.h"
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
    unsigned defers = 0, busy = 0, refuse = 0, deaf = 0, talks = 0, writes = 0, lanesOf = 3;             // the halves of the PHY that reach the screen: 1 the first, 2 the second
    // The two wires
    std::vector<uint8_t> out, in;
    size_t place = 0;

    static constexpr uint32_t dp = kHdmiDp, phy = kHdmiPhy, clk = kHdmiClocks, m = kHdmiMdss, gcc = kHdmiGcc;
    Laptop() {
        reg[gcc + 0xa3024] = 1;
        reg[clk + 0x9000] = 1u << 31;
        reg[m + SHENG_DPU_VIG0 + 0x48] = 0x87;
        // The display controller's clock: PLL 0 at 1725 MHz over 3, 575 MHz
        reg[clk + 0x80e0] = 1u << 8 | 5;
        reg[clk + 0x10] = 89;
        reg[clk + 0x14] = 55296;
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
    // The USB-C port's part has the same registers in other places. This has them as in Linux, and nothing of the HDMI socket may be touched then.
    bool plug = false;
    uint32_t moved(uint32_t at) {
        if (!plug) return at;
        static constexpr uint32_t pairs[][3] = {
            {0x00fda000, 0x3000, phy}, {0x0ae98000, 0x2000, dp}, {m + 0x39000, 0x400, m + 0x3b000}, {kHdmiTcsr + 0x15120, 4, kHdmiTcsr + 0x15124},
            {gcc + 0x2a000, 4, gcc + 0xa3000}, {gcc + 0x2a010, 4, gcc + 0xa3010}, {gcc + 0x2a024, 8, gcc + 0xa3024}, {gcc + 0xa1074, 8, gcc + 0xa2074},
            {gcc + 0xa1060, 12, gcc + 0xa2060}, {gcc + 0x2b0d8, 4, gcc + 0x110d8}, {clk + 0x8208, 8, clk + 0x823c}, {clk + 0x8064, 4, clk + 0x8080},
            {clk + 0x806c, 4, clk + 0x8084}, {clk + 0x81d8, 20, clk + 0x8258}, {clk + 0x805c, 4, clk + 0x8078}, {clk + 0x8224, 8, clk + 0x8288}, {clk + 0x8074, 4, clk + 0x8090}};
        for (const auto &p : pairs) {
            if (within(at, p[0], p[1])) return at - p[0] + p[2];
            if (within(at, p[2], p[1])) bad("the HDMI socket", at);
        }
        return at;
    }
    uint32_t read(uint32_t at) {
        at = moved(at);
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
        at = moved(at);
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
        if (at == dp + 0x230 && value & 2) stuck = false;
        if (at == dp + 0x238 && value & 0x200) talk(value);
    }
    bool sticky = false, stuck = false;                     // one refusal, and all is refused until this side's part is reset
    void answer(uint32_t bits) { reg[dp + 0x20] |= bits; }
    void talk(uint32_t control) {
        CHECK(out.size() >= 4);
        if (!present || quiet || !(reg[dp + 0x230] & 1)) return;
        if (stuck) { answer(SHENG_DP_INTR_NACK_DEFER); return; }
        const bool i2c = control & 0x100, reading = out[0] & 0x10;
        if (refuse && !(reading && !i2c && !out[1] && !out[2] && !(out[0] & 15) && out[3])) { --refuse; answer(SHENG_DP_INTR_NACK_DEFER); return; }   // all but DPCD 0
        const uint32_t address = uint32_t(out[0] & 15) << 16 | uint32_t(out[1]) << 8 | out[2], bytes = out[3] + 1u;
        CHECK(bytes <= 16 && out.size() == 4 + (reading ? 0 : bytes));
        if (busy) { --busy; answer(i2c ? SHENG_DP_INTR_I2C_DEFER : SHENG_DP_INTR_NACK_DEFER); return; }
        if (sticky && !reading && !writes++) { stuck = true; answer(SHENG_DP_INTR_NACK_DEFER); return; }   // the first write is too early
        in.assign(bytes, 0);
        if (i2c && deaf) { --deaf; ++talks; answer(SHENG_DP_INTR_NACK_DEFER); return; }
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
    // qmp_v4_configure_dp_phy and qmp_combo_configure_dp_mode: each half has power and sends (0x3f), or rests (0x15).
    bool wires() {
        const uint32_t power = reg[phy + 0x2218], first = reg[phy + 0x448], second = reg[phy + 0xa48];
        return first == (lanesOf & 1 ? 0x3f : 0x15) && second == (lanesOf & 2 ? 0x3f : 0x15) && !(power & 8) == !(lanesOf & 1) && !(power & 0x10) == !(lanesOf & 2);
    }
    // What the screen makes of the lanes.
    uint8_t status(unsigned i) {
        const unsigned lanes = dpcd[0x101] & 15, wanted = dpcd[0x102] & 15;
        const uint32_t now = rate(), state = reg[dp + 0x404];
        const bool heard = linkClock() && now && sheng_dp_khz_to_bw_code(now) == dpcd[0x100] && now <= mostRate && reg[dp + 0x438] == wantOrder &&
                           wires() && lanes == (reg[dp + 0x408] >> 4 & 3) + 1;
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

static bool all(const ShengDpTiming &) { return false; }
static ShengDpTiming choose(HdmiLink<Laptop> &link)
{
    ShengDpTiming modes[SHENG_DP_MAX_MODES];
    unsigned best = 0;
    uint8_t chip[4];
    link.chip(chip);
    const unsigned n = hdmiModes(link.state.info, hdmiLimits(link.state, chip, link.displayKHz()), modes, best, all);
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
        CHECK(!link.sound(true));                   // not before there is a picture
        CHECK(link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
        // The sound's packets: heads and check bytes as Linux works them out, the clock for a link of 1.62 Gbit/s, then the switch.
        const uint32_t kLink = l.dp + 0x400;
        l.reg[kLink + 0x228] = 0x100;
        l.reg[kLink + 0x22c] = 7;
        CHECK(link.sound(true));
        CHECK(l.reg[kLink + 0x200] == 1 && l.reg[kLink + 0x210] == (1u << 31 | 1u << 14 | 1u << 8) && l.reg[kLink + 0x228] == 0x100166 && l.reg[kLink + 0x22c] == 4);
        CHECK(l.reg[kLink + 0x240] == dpPair(0, 2) && l.reg[kLink + 0x244] == dpPair(0, 1) && l.reg[kLink + 0x230] == dpPair(0, 1));
        CHECK(l.reg[kLink + 0x234] == 0x33443517 && l.reg[kLink + 0x2ac] == 0x3344d71b && l.reg[kLink + 0x2a8] == dpPair(0, 0x84));
        CHECK(link.sound(false) && l.reg[kLink + 0x200] == 0);
        FINE(l);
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
    {
        // A screen like a fast 1440p one: 60, 120 and 144 pictures a second, and one that no HDMI 2.0 carries.
        Laptop l;
        std::vector<uint8_t> e(256);
        memcpy(e.data(), screen(false).data(), 128);
        e[126] = 1;
        timing(e.data() + 54, 241500, 2560, 160, 1440, 41, 48, 32, 3, 5);
        uint8_t *x = e.data() + 128;
        const uint8_t blocks[] = {2, 3, 24, 0, 0x43, 16, 63, 0x90, 0x67, 0x03, 0x0c, 0, 0x10, 0, 0, 0x44, 0x67, 0xd8, 0x5d, 0xc4, 1, 120, 0x80, 0};
        memcpy(x, blocks, sizeof blocks);
        timing(x + 24, 497750, 2560, 160, 1440, 85, 48, 32, 3, 5);
        timing(x + 42, 586000, 2560, 80, 1440, 101, 8, 32, 48, 6);
        timing(x + 60, 645000, 2560, 80, 1440, 113, 8, 32, 48, 6);
        sum(e);
        l.edid = e;
        l.dpcd[1] = 0x14;                                   // the A14's chip
        l.dpcd[5] = 0x11;
        const uint8_t socket[4] = {0x0b, 240, 0, 0};
        memcpy(l.dpcd + 0x80, socket, 4);
        l.mostRate = 540000;
        HdmiLink<Laptop> link(l);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone);
        CHECK(link.displayKHz() / 1000 == 575 || link.displayKHz() / 1000 == 574);
        hdmiNumbered(link.state);
        uint8_t chip[4];
        link.chip(chip);
        CHECK(chip[1] == 240);
        const HdmiLimits fits = hdmiLimits(link.state, chip, link.displayKHz());
        CHECK(fits.chip == 600000 && fits.screen == 600000 && fits.link > 600000);
        ShengDpTiming modes[SHENG_DP_MAX_MODES], fast = {};
        unsigned best = 9, n = hdmiModes(link.state.info, fits, modes, best, all);
        for (unsigned i = 0; i < n; ++i) printf("  %ux%u@%u %u%s\n", modes[i].h_active, modes[i].v_active, modes[i].refresh_hz, modes[i].pixel_clock_khz, i == best ? " first" : "");
        CHECK(modes[best].h_active == 2560 && modes[best].refresh_hz == 60);        // the usual one first
        bool has120 = false, has165 = false, has1080p120 = false;
        for (unsigned i = 0; i < n; ++i) {
            has120 |= modes[i].pixel_clock_khz == 497750;
            has165 |= modes[i].pixel_clock_khz > 600000;
            has1080p120 |= modes[i].h_active == 1920 && modes[i].refresh_hz == 120;
            if (modes[i].pixel_clock_khz == 586000) fast = modes[i];
        }
        CHECK(has120 && !has165 && has1080p120 && fast.h_active);
        // The whole way with the fastest: twice the lanes' clock, two halves.
        CHECK(link.link(fast) == kHdmiDone && link.state.rate == 540000 && link.show(fast, 0x90000000, 10240, false) == kHdmiDone);
        CHECK(link.state.plan.dual_lm && l.reg[kHdmiMdss + SHENG_DPU_DMA5 + 0x08] == 1280 && l.reg[kHdmiMdss + SHENG_DPU_MERGE3D2] == 0);
        const uint32_t pm = l.reg[kHdmiClocks + 0x8260], pn = (~l.reg[kHdmiClocks + 0x8264] & 0xffff) + pm;
        CHECK(pm && uint64_t(1350000) * pm / pn == 293000);
        FINE(l);
        // Without one that failed, with a slow or unknown clock of the display controller, and with a chip or screen that does less.
        CHECK(hdmiModes(link.state.info, fits, modes, best, [&](const ShengDpTiming &m) { return sameMode(m, fast); }) == n - 1);
        for (int kind = 0; kind < 4; ++kind) {
            HdmiLimits less = fits;
            (kind == 0 ? less.display : kind == 1 ? less.display : kind == 2 ? less.chip : less.screen) = kind == 0 ? 0 : kind == 1 ? 200000 : 340000;
            const unsigned few = hdmiModes(link.state.info, less, modes, best, all);
            CHECK(few && few < n && modes[best].h_active == 2560 && modes[best].refresh_hz == 60);
            for (unsigned i = 0; i < few; ++i) CHECK(modes[i].pixel_clock_khz <= 340000);
        }
        l.reg[kHdmiMdss + 0x1014] = 1u << 22;
        CHECK(link.ranDry() == 2);
    }
    {
        // The trial of a fast mode: one that works, too few pictures, too few pixels, a noisy link, and a screen that goes away twice.
        const ShengDpTiming fast = {497750, 2560, 160, 48, 32, 1440, 85, 3, 5, 120, 0, 0, 0}, usual = {241500, 2560, 160, 48, 32, 1440, 41, 3, 5, 60, 0, 0, 1};
        for (int kind = 0; kind < 5; ++kind) {
            HdmiTrial t = {};
            t.begin(usual);
            CHECK(!t.on && !t.bad(250, 0, true, 9999));
            t.begin(fast);
            CHECK(t.on && !t.bad(100000, 4000000000u, true, 9999));    // the first look after a change says nothing
            bool bad = false;
            unsigned looks = 0;
            for (; looks < 60 && t.on && !bad; ++looks) bad = t.bad(250, kind == 1 ? 15 : 30, kind == 2, kind == 3 ? 900 : 0);
            CHECK(bad == (kind >= 1 && kind <= 3) && looks < 60);
            if (kind != 4) continue;
            t.begin(fast);
            CHECK(!t.gone());
            t.on = false;
            t.begin(usual);
            t.begin(fast);
            CHECK(t.gone());
        }
    }
    {
        // The looks of a14-usb-54, 251 ms apart: 120, 144 and 60 pictures a second worked and were taken for too many. And ones that are wrong.
        const struct { uint32_t kHz; uint16_t w, h; uint8_t hz; uint32_t percent; bool good; } runs[] = {
            {497750, 2560, 1440, 120, 100, true}, {580080, 2560, 1440, 144, 100, true}, {594000, 3840, 2160, 60, 100, true},
            {497750, 2560, 1440, 120, 85, false}, {580080, 2560, 1440, 144, 115, false}, {594000, 3840, 2160, 60, 50, false}};
        for (const auto &r : runs) for (uint32_t each = 200; each <= 1700; each += 17) {
            ShengDpTiming m = {};
            m.pixel_clock_khz = r.kHz; m.h_active = r.w; m.v_active = r.h; m.refresh_hz = r.hz;
            HdmiTrial t = {};
            t.begin(m);
            bool bad = t.bad(each, 7, false, 0);
            uint64_t time = 0, before = 0;
            for (unsigned i = 0; i < 100 && t.on && !bad; ++i) {
                time += each;
                const uint64_t now = time * r.hz * r.percent / 100000;
                bad = t.bad(each, uint32_t(now - before), false, 0);
                before = now;
            }
            CHECK(bad == !r.good);
        }
    }
    {
        // What runs for a mode that did not work: the same size, or the largest that does.
        ShengDpTiming m[5] = {};
        const struct { uint32_t kHz; uint16_t w, h; uint8_t hz; } from[5] = {{580080, 2560, 1440, 144}, {148500, 1920, 1080, 60}, {241500, 2560, 1440, 60},
                                                                            {346500, 1920, 1080, 144}, {594000, 3840, 2160, 60}};
        for (unsigned i = 0; i < 5; ++i) { m[i].pixel_clock_khz = from[i].kHz; m[i].h_active = from[i].w; m[i].v_active = from[i].h; m[i].refresh_hz = from[i].hz; }
        CHECK(hdmiStandIn(m, 5, 0) == 2 && hdmiStandIn(m, 5, 3) == 1 && hdmiStandIn(m, 5, 4) == 2);
        CHECK(hdmiStandIn(m, 1, 0) == 1);
        const Fit whole = Fit{{0, 0, 2880, 1620}, {0, 0, 3840, 2160}, 3840, 2160}.onto(2560, 1440);
        CHECK(whole.valid(2880, 1620) && whole.to.width == 2560 && whole.to.height == 1440 && whole.width == 2560 && whole.height == 1440);
        for (uint32_t x = 0; x < 3840; x += 77) {
            const Fit part = Fit{{0, 0, 100, 100}, {x, x / 2, 3840 - x, 2160 - x / 2}, 3840, 2160}.onto(2560, 1440);
            CHECK(part.valid(100, 100));
        }
        CHECK((Fit{{0, 0, 9, 9}, {3839, 2159, 1, 1}, 3840, 2160}.onto(640, 480).valid(9, 9)));
    }
    for (unsigned kind = 0; kind < 4; ++kind) {
        // The second USB-C port, with the plug either way up, on two lanes beside USB 3 or on all four. The other half of the PHY stays off.
        const bool turned = kind & 1, shared = kind & 2;
        Laptop l;
        l.plug = true;
        l.edid = screen(false);
        l.lanesOf = !shared ? 3 : turned ? 1 : 2;
        HdmiLink<Laptop> link(l);
        link.use(kPlugSocket, turned, shared);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone);
        CHECK(l.reg[kHdmiPhy] == (shared ? 3 : 2) && l.reg[kHdmiPhy + 0x10] == (2 | uint32_t(turned)) && l.reg[kHdmiPhy + 0x1c] == (shared ? 0x30 : 0x3c));
        CHECK(link.state.caps.max_lanes == (shared ? 2 : 4));
        const ShengDpTiming mode = choose(link);
        CHECK(link.link(mode) == kHdmiDone && link.state.lanes == (shared ? 2 : 4) && link.state.rate == (shared ? 270000 : 162000) && link.alive());
        CHECK(link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
        CHECK((l.reg[kHdmiClocks + 0x8240] >> 8 & 7) == 2 && (l.reg[kHdmiClocks + 0x825c] >> 8 & 7) == 4);     // the second PHY's clocks
        const uint32_t control = kHdmiMdss + SHENG_DPU_CTL1;
        CHECK(l.reg[control + 0xf4] == 1u << 4 && l.reg[control + 0x110] == 1u << 4 && l.reg[kHdmiPhy + 0x221c] == (turned ? 0x4c : 0x5c));
        link.stop();
        for (uint32_t c : {0x8080u, 0x8084u, 0x8078u, 0x8090u}) CHECK(!(l.reg[kHdmiClocks + c] & 1));
        FINE(l);
        // The HDMI socket after it.
        l.plug = false;
        l.lanesOf = 3;
        link.use(kHdmiSocket);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone && link.state.caps.max_lanes == 4 && link.link(mode) == kHdmiDone);
        CHECK(link.state.lanes == 4 && link.show(mode, 0x90000000, 7680, true) == kHdmiDone && l.reg[control + 0xf4] == 1u << 6);
        FINE(l);
        for (uint32_t bit : {20u, 16u}) {                   // INTF_4 and INTF_6 without pixels
            l.reg[kHdmiMdss + 0x1014] = 1u << bit;
            link.use(kPlugSocket);
            CHECK(link.ranDry() == (bit == 20));
        }
    }
    {
        // The dock of a14-usb-70 and 71: it refuses the first write, and then nothing gets through any more until a reset.
        Laptop l;
        l.plug = l.sticky = true;
        l.edid = screen(false);
        l.lanesOf = 2;
        HdmiLink<Laptop> link(l);
        link.use(kPlugSocket, false, true);
        CHECK(link.start() == kHdmiDone && link.ask() == kHdmiDone);
        printf("  one refusal that sticks: refused=%u after=%x reads=%u\n", link.state.refused, link.state.after, link.state.reads);
        CHECK(link.state.after == 6 && link.state.reads == 1 && link.state.sinks == 1);
        CHECK(link.link(choose(link)) == kHdmiDone);
        FINE(l);
    }
    {
        // A dock that refuses to hand over the screen's description, for a while or for good (a14-usb-70).
        for (unsigned deaf : {0u, 60u, 90u, 100000u}) {
            Laptop l;
            l.plug = true;
            l.edid = screen(false);
            l.lanesOf = 2;
            l.deaf = deaf;
            HdmiLink<Laptop> link(l);
            link.use(kPlugSocket, false, true);
            CHECK(link.start() == kHdmiDone);
            const uint64_t from = l.us;
            const HdmiStep step = link.ask();
            printf("  refused %u times: step=%d reads=%u after %llu ms\n", l.talks, step, link.state.reads, (unsigned long long)(l.us - from) / 1000);
            CHECK(l.us - from < 3000000 && step == (deaf > 1000 ? kHdmiNoPicture : kHdmiDone));
            CHECK(!link.state.refusals == !deaf);
            if (!step) {                                    // with a number of its own, and still in order
                CHECK(sheng_dp_edid_checksum_ok(link.state.edid) && link.state.edid[15] == (l.edid[15] ^ 0x40) && !strcmp(link.state.info.name, "Test"));
                HdmiLink<Laptop> later(l);
                later.use(kPlugSocket, false, true);
                CHECK(later.assume(link.state.edid, link.state.edidBytes) && !memcmp(later.state.edid, link.state.edid, 128) && !strcmp(later.state.info.name, "Test"));
                continue;
            }
            CHECK(link.assume(nullptr, 0) && sheng_dp_edid_checksum_ok(link.state.edid) && !strcmp(link.state.info.name, "USB-C"));
            const ShengDpTiming mode = choose(link);
            CHECK(mode.h_active == 1920 && mode.v_active == 1080 && mode.refresh_hz == 60 && mode.pixel_clock_khz == 148500);
            CHECK(link.link(mode) == kHdmiDone && link.show(mode, 0x90000000, 7680, true) == kHdmiDone);
            FINE(l);
        }
    }
    {
        // The quick look at a dock: at once, late, and one that never does. The chip's clocks and the PHY stay as they are between looks.
        Laptop l;
        l.plug = true;
        l.edid = screen(true);
        l.lanesOf = 2;
        l.deaf = 0;
        HdmiLink<Laptop> link(l);
        link.use(kPlugSocket, false, true);
        CHECK(link.start() == kHdmiDone);
        uint32_t values[HdmiLink<Laptop>::kWords], where[HdmiLink<Laptop>::kWords];
        CHECK(link.picture(values, where) == HdmiLink<Laptop>::kWords && where[0] == kPlugPhy);
        FINE(l);
        l.refuse = 60;
        unsigned looks = 0;
        uint64_t most = 0;
        HdmiStep step = kHdmiNoPicture;
        for (; looks < 30 && step; ++looks) {
            const uint64_t from = l.us;
            step = link.look(true, looks & 1);
            most = l.us - from > most ? l.us - from : most;
            if (step) CHECK(!(link.state.steps & 6) && !link.state.sinks && link.state.refused);
        }
        printf("  a dock that is busy for a while: answered at look %u, a look takes up to %llu ms\n", looks, (unsigned long long)most / 1000);
        CHECK(!step && looks > 2 && link.state.steps == 15 && link.state.edidBytes == 256 && most < 100000);
        CHECK(link.link(choose(link)) == kHdmiDone);
        FINE(l);
        link.linkOff();
        CHECK(link.look(false, false) == kHdmiDone && link.state.steps == 13);
        FINE(l);
    }
    {
        // When the USB-C port is looked at. 0x144: a dock with a screen, 0x104: one that has not said so.
        struct Seen { unsigned on = 0, asks = 0, link = 0, chip = 0, off = 0, blind = 0; };
        const auto looks = [](PlugWatch &w, uint32_t word, uint32_t from, uint32_t rounds) {
            Seen n;
            for (uint32_t r = from; r < from + rounds; ++r) {
                const bool was = w.on;
                const PlugStep step = w.due(word, r);
                n.on += step == kPlugOn;
                n.link += step == kPlugLinkAgain;
                n.chip += step == kPlugChipAgain;
                n.off += step == kPlugOff;
                if (step == kPlugAsk) { ++n.asks; n.blind += w.blind(); }
                CHECK(step == kPlugNothing || (step == kPlugOn) == !was);       // on first, and nothing is asked of what is off
                CHECK(w.on == (was ? step != kPlugOff : step == kPlugOn));
            }
            return n;
        };
        PlugWatch w;
        CHECK(w.due(0, 1) == kPlugNothing && w.due(0x104, 2) == kPlugOn);                               // before it names a screen
        CHECK(w.due(0x104, 3) == kPlugNothing && w.due(0x244, 7) == kPlugAsk && !w.strict() && w.rouse());
        Seen n = looks(w, 0x244, 8, 100000);
        printf("  a dock that never answers: on=%u asks=%u link again=%u chip again=%u off=%u blind=%u\n", n.on, n.asks, n.link, n.chip, n.off, n.blind);
        CHECK(n.asks == 79 && n.link == 1 && n.chip == 1 && n.off == 3 && n.on == 2 && n.blind == 5 && !w.on);
        CHECK(w.due(0, 200000) == kPlugNothing);
        w = {};
        n = looks(w, 0x104, 100, 21);
        CHECK(n.on == 1 && n.asks == 1 && !w.strict());                                                 // silent: asked after 5 s
        n = looks(w, 0x104, 121, 100000);
        CHECK(n.asks == 9 && w.on);                                                                     // and not forever
        CHECK(w.due(0x244, 200000) == kPlugAsk);                                                        // now it says so
        w.good();
        CHECK(w.due(0x304, 200002) == kPlugNothing && w.strict() && w.due(0x304, 200022) == kPlugAsk);  // the screen was switched off
        CHECK(w.due(0x484, 200024) == kPlugOff && w.due(0x484, 200025) == kPlugOn && !w.strict());      // plugged in the other way up
        CHECK(w.due(0, 200026) == kPlugOff && w.due(0, 200027) == kPlugNothing);
        unsigned all = 0;                                                                               // a screen that comes and goes for ever
        for (uint32_t i = 0; i < 1000; ++i) all += looks(w, i << 8 | (i & 1 ? 0xc4 : 0x84), 300000 + 400 * i, 400).asks;
        CHECK(all <= 11 * 80);
        CHECK(!PlugWatch::gone(0x144, 0x244) && PlugWatch::gone(0x144, 0x204) && PlugWatch::gone(0x144, 0x2c4) && PlugWatch::gone(0x144, 0));
        CHECK(!PlugWatch::gone(0x104, 0x244) && !PlugWatch::gone(0x104, 0x204) && PlugWatch::gone(0x104, 0));
    }
    puts("a14-hdmi: PASS");
}
