// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "ShengDpCore.h"

// The A14's HDMI socket: display controller > DisplayPort controller 2 > the third USB-C PHY, which only does DisplayPort here > a PS185
// chip that makes HDMI of it. After UniXNU-sheng's ShengDp.cpp, with the values of Linux: phy-qcom-qmp-combo.c (x1e80100_usb3dpphy_cfg),
// dispcc-x1e80100.c, gcc-x1e80100.c, dpu_9_2_x1e80100.h, hamoa.dtsi, x1-asus-zenbook-a14.dtsi. ShengDpCore.h is theirs, unchanged.
// The panel has controller 3, INTF_5 and the first pipes, which nothing here writes to. Without the hardware itself: tests/a14-hdmi.cpp.
// Io: read(address), write(address, value), sleep(ms), delay(us).
namespace a14 {

constexpr uint32_t kHdmiPin = 126;
constexpr uint32_t kHdmiPhy = 0x00fdf000, kHdmiDp = 0x0ae9a000, kHdmiClocks = 0x0af00000, kHdmiMdss = 0x0ae00000;
constexpr uint32_t kHdmiGcc = 0x00100000, kHdmiTcsr = 0x01fc0000, kHdmiTlmm = 0x0f100000;

struct DpValue { uint16_t at; uint8_t value; };
// A list to loop over: the kernel has no <initializer_list>.
template<class T, unsigned N> struct Few {
    T values[N];
    constexpr const T *begin() const { return values; }
    constexpr const T *end() const { return values + N; }
};
template<class T, class... U> Few(T, U...) -> Few<T, 1 + sizeof...(U)>;

// qmp_v6_n4_dp_serdes_tbl, what the four rates add to it, and qmp_v6_n4_dp_tx_tbl
constexpr DpValue kDpSerdes[] = {
    {0x17c, 0x15}, {0x110, 0x3b}, {0xe4, 0x02}, {0xe0, 0x0c}, {0xe8, 0x06}, {0x164, 0x30}, {0xf4, 0x07}, {0x78, 0x36}, {0x74, 0x16}, {0x70, 0x06},
    {0x88, 0x34}, {0x90, 0x00}, {0x94, 0xc0}, {0x174, 0x12}, {0xa0, 0x3f}, {0xa4, 0x00}, {0x140, 0x00}, {0xbc, 0x0a}, {0x7c, 0x14}, {0x13c, 0x00},
    {0xdc, 0x17}, {0x170, 0x0f}};
constexpr uint16_t kDpRateAt[14] = {0x3c, 0x88, 0x120, 0x98, 0x80, 0x84, 0x58, 0x5c, 0xc0, 0xc4, 0xcc, 0xd0, 0x60, 0x64};
struct DpRate { uint32_t kHz; uint8_t divide; uint8_t values[14]; };
constexpr DpRate kDpRates[4] = {
    {162000, 1, {0x05, 0x34, 0x04, 0x0b, 0x37, 0x04, 0x71, 0x0c, 0x01, 0x00, 0x6b, 0x02, 0x92, 0x01}},
    {270000, 1, {0x03, 0x34, 0x08, 0x0b, 0x07, 0x07, 0x71, 0x0c, 0x01, 0x00, 0x6b, 0x02, 0x92, 0x01}},
    {540000, 2, {0x01, 0x46, 0x08, 0x05, 0x0f, 0x0e, 0x97, 0x10, 0x01, 0x00, 0x6b, 0x02, 0x18, 0x02}},
    {810000, 0, {0x00, 0x34, 0x08, 0x0b, 0x17, 0x15, 0x71, 0x0c, 0x01, 0x00, 0x6b, 0x02, 0x92, 0x01}}};
constexpr DpValue kDpTx[] = {
    {0xb0, 0x40}, {0x20, 0x00}, {0xe4, 0xff}, {0x08, 0x0f}, {0x1c, 0x03}, {0xac, 0x0f}, {0x54, 0x00}, {0x30, 0x11}, {0x34, 0x11}, {0xd8, 0x01}};
constexpr uint8_t kDpAux[10] = {0x00, 0x13, 0xa4, 0x00, 0x0a, 0x26, 0x0a, 0x03, 0xb7, 0x03};

// qmp_dp_v6_*_hbr_rbr and qmp_dp_v5_*_hbr3_hbr2: how strong, and how much stronger the edges, for the levels that the other side asks for
constexpr uint8_t kDpSwing[2][4][4] = {
    {{0x27, 0x2f, 0x36, 0x3f}, {0x31, 0x3e, 0x3f, 0xff}, {0x36, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff}},
    {{0x22, 0x32, 0x36, 0x3a}, {0x29, 0x39, 0x3f, 0xff}, {0x30, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff}}};
constexpr uint8_t kDpEdges[2][4][4] = {
    {{0x20, 0x2d, 0x34, 0x3a}, {0x20, 0x2e, 0x35, 0xff}, {0x20, 0x2e, 0xff, 0xff}, {0x22, 0xff, 0xff, 0xff}},
    {{0x20, 0x2c, 0x35, 0x3b}, {0x22, 0x2e, 0x36, 0xff}, {0x22, 0x31, 0xff, 0xff}, {0x24, 0xff, 0xff, 0xff}}};

enum HdmiStep : int {
    kHdmiDone, kHdmiNoPower, kHdmiNoClock, kHdmiNoDisplayPower, kHdmiNoAnswer, kHdmiNoPicture, kHdmiNoPll, kHdmiNoLinkClock, kHdmiNoLanes,
    kHdmiNoLock, kHdmiNoEven, kHdmiNoPixelClock, kHdmiBadMode, kHdmiNoStream
};

struct HdmiState {
    bool on, linked, showing;               // the PHY has power, the link runs, the display controller sends pictures
    bool linkClock, pixelClock;
    uint8_t lanes, order, dpcd[16], edid[512], sinks;
    uint32_t edidBytes, rate, status, auxErrors, pll, common, phy, ready;
    ShengDpDpcdCaps caps;
    ShengDpEdidInfo info;
    ShengDpTiming mode;
    ShengDpDpuPlan plan;
};

template<class Io>
class HdmiLink {
    Io &io;
    static constexpr uint32_t kSerdes = kHdmiPhy + 0x2000, kLanes = kHdmiPhy + 0x2200, kTx0 = kHdmiPhy + 0x400, kTx1 = kHdmiPhy + 0xa00;
    static constexpr uint32_t kAux = kHdmiDp + 0x200, kLink = kHdmiDp + 0x400, kStream = kHdmiDp + 0x1000;
    static constexpr uint32_t kControl = kHdmiMdss + SHENG_DPU_CTL1, kOut = kHdmiMdss + 0x3b000, kOutBit = 1u << 6;     // CTL_1, INTF_6

    void set(uint32_t at, uint32_t clear, uint32_t value) const { io.write(at, (io.read(at) & ~clear) | value); }
    bool wait(uint32_t at, uint32_t mask, uint32_t value, unsigned ms) const {
        for (unsigned i = 0; i < ms * 10; ++i) {
            if ((io.read(at) & mask) == value) return true;
            io.delay(100);
        }
        return (io.read(at) & mask) == value;
    }
    bool clock(uint32_t at, bool look = true) const {
        set(at, 0, 1);
        return !look || wait(at, 1u << 31, 0, 2);
    }
    void clockOff(uint32_t at) const {
        set(at, 1, 0);
        (void)wait(at, 1u << 31, 1u << 31, 1);
    }
    bool source(uint32_t at, uint32_t config) const {
        io.write(at + 4, config);
        set(at, 0, 1);
        return wait(at, 1, 0, 10);
    }
    void swing(uint32_t rate, uint8_t level, uint8_t edges) const {
        const bool fast = rate > 270000;
        const uint8_t a = kDpSwing[fast][level & 3][edges & 3], b = kDpEdges[fast][level & 3][edges & 3];
        if (a == 0xff || b == 0xff) return;
        for (uint32_t tx : Few{kTx0, kTx1}) {
            io.write(tx + 0x14, a | 0x20);
            io.write(tx + 0x0c, b | 0x20);
        }
    }

    // One message to the other side, over the two wires beside the lanes. Answers how many bytes, or -1 no, -2 not now, -3 nothing came back.
    int message(bool i2c, bool in, uint32_t address, uint8_t *data, unsigned size, bool more) {
        if (const uint32_t old = io.read(kHdmiDp + 0x20) & SHENG_DP_INTR_AUX_ALL) io.write(kHdmiDp + 0x20, old << 1);
        const uint8_t head[4] = {uint8_t((address >> 16 & 15) | (in ? 0x10 : 0)), uint8_t(address >> 8), uint8_t(address), uint8_t(size - 1)};
        for (unsigned i = 0; i < 4 + (in ? 0 : size); ++i) io.write(kAux + 0x34, uint32_t(i < 4 ? head[i] : data[i - 4]) << 8 | (i ? 0 : 1u << 31));
        io.write(kAux + 0x38, 0);
        (void)io.read(kLanes + 0xe0);
        for (uint32_t value : Few{0x1fu, 0x9fu, 0u}) io.write(kLanes + 0x58, value);
        io.write(kAux + 0x38, 0x200 | (i2c ? 0x100 | (more ? 0x800 : 0) : 0));
        uint32_t answer = 0;
        for (unsigned i = 0; i < 2500 && !answer; ++i) {
            io.delay(20);
            answer = io.read(kHdmiDp + 0x20) & SHENG_DP_INTR_AUX_ALL;
        }
        if (answer) io.write(kHdmiDp + 0x20, answer << 1);
        set(kAux + 0x38, 0x200, 0);
        state.status = answer;
        if (!answer || (answer & (SHENG_DP_INTR_TIMEOUT | SHENG_DP_INTR_AUX_ERR | SHENG_DP_INTR_WRONG_ADDR | SHENG_DP_INTR_WRONG_CNT))) {
            ++state.auxErrors;
            auxReset();
            return -3;
        }
        if (answer & (SHENG_DP_INTR_NACK_DEFER | SHENG_DP_INTR_I2C_DEFER)) return -2;
        if (answer & SHENG_DP_INTR_I2C_NACK) return -1;
        if (!(answer & SHENG_DP_INTR_AUX_DONE)) return -3;
        if (in) {
            io.write(kAux + 0x34, 1u << 31 | 1);
            (void)io.read(kAux + 0x34);
            for (unsigned i = 0; i < size; ++i) data[i] = uint8_t(io.read(kAux + 0x34) >> 8);
        }
        return int(size);
    }
    bool transfer(bool i2c, bool in, uint32_t address, uint8_t *data, unsigned size, bool more = false, unsigned tries = 8) {
        static constexpr uint8_t kTuning[3] = {0x23, 0x1d, 0x13};
        for (unsigned i = 0; i < tries; ++i) {
            const int answer = message(i2c, in, address, data, size, more);
            if (answer == int(size)) return true;
            if (answer == -3 && i % 2) io.write(kLanes + 0x24, kTuning[i / 2 % 3]);
            io.sleep(answer == -2 ? 1 : 2);
        }
        return false;
    }
    bool put(uint32_t address, uint8_t value) { return transfer(false, false, address, &value, 1); }
    void auxReset() const {
        set(kAux + 0x30, 0, 2);
        io.delay(1000);
        set(kAux + 0x30, 2, 0);
    }
    bool block(unsigned number, uint8_t *to) {
        for (unsigned at = 0; at < 128; at += 16) {
            uint8_t part = uint8_t(number / 2), offset = uint8_t((number & 1) * 128 + at);
            if (part && !transfer(true, false, 0x30, &part, 1, true)) return false;
            if (!transfer(true, false, 0x50, &offset, 1, true) || !transfer(true, true, 0x50, to + at, 16)) return false;
        }
        return sheng_dp_edid_checksum_ok(to);
    }

    // The order of Linux's qmp_v4_configure_dp_phy, up to where the PHY makes a clock.
    HdmiStep pll(const DpRate &rate, unsigned lanes) {
        io.write(kLanes + 0x14, 0x0f);
        for (const DpValue &v : kDpSerdes) io.write(kSerdes + v.at, v.value);
        for (unsigned i = 0; i < 14; ++i) io.write(kSerdes + kDpRateAt[i], rate.values[i]);
        for (uint32_t tx : Few{kTx0, kTx1}) for (const DpValue &v : kDpTx) io.write(tx + v.at, v.value);
        io.write(kLanes + 0x18, 0x01 | 0x04 | 0x20 | 0x40 | 0x10 | (lanes == 4 ? 0x08 : 0));
        io.write(kLanes + 0x1c, 0x5c);
        io.write(kLanes + 0x24, 0x13);
        io.write(kLanes + 0x28, 0xa4);
        io.write(kLanes + 0x78, 0x05);
        io.write(kLanes + 0x9c, 0x05);
        io.write(kLanes + 0x70, rate.divide);
        for (uint32_t value : Few{0x01, 0x05, 0x01, 0x09}) io.write(kLanes + 0x10, value);
        io.write(kSerdes + 0x118, 0x20);
        const bool ready = wait(kSerdes + 0x1f8, 1, 1, 10) && wait(kSerdes + 0x1d0, 3, 3, 10);
        state.pll = io.read(kSerdes + 0x1f8);
        state.common = io.read(kSerdes + 0x1d0);
        if (!ready) return kHdmiNoPll;
        io.write(kLanes + 0x10, 0x19);
        const bool locked = wait(kLanes + 0xe4, 3, 3, 10);
        state.phy = io.read(kLanes + 0xe4);
        return locked ? kHdmiDone : kHdmiNoPll;
    }
    // ... and the rest, once the controller runs on that clock.
    HdmiStep lanesOn(unsigned lanes) {
        io.write(kTx0 + 0x4c, 0x10);
        io.write(kTx0 + 0x48, lanes == 4 ? 0x3f : 0x15);
        io.write(kTx1 + 0x4c, 0x10);
        io.write(kTx1 + 0x48, 0x3f);
        io.write(kLanes + 0x10, 0x18);
        io.delay(2000);
        io.write(kLanes + 0x10, 0x19);
        const bool ready = wait(kLanes + 0xe4, 2, 2, 10);
        state.phy = io.read(kLanes + 0xe4);
        if (!ready) return kHdmiNoLanes;
        for (uint32_t tx : Few{kTx0, kTx1}) io.write(tx + 0x50, 0x0a);
        swing(state.rate, 0, 0);
        return kHdmiDone;
    }

    void configure() const {
        io.write(kLink + 0x38, state.order);
        io.write(kLink + 0x54, 0x2000);
        io.write(kLink + 0x180, 0);
        // a quarter of the link clock, lanes, whole pictures, a fixed ratio of the clocks, 8 bits
        io.write(kLink + 0x08, 2u << 13 | uint32_t(state.lanes - 1) << 4 | (state.caps.enhanced_frame ? 1u << 6 : 0) | 1u << 8 | 7);
        io.write(kLink + 0x2c, 0x21);
        set(kLink + 0x44, 0x1f, state.lanes == 4 ? 5 : state.lanes == 2 ? 8 : 14);
    }
    void mainLink() const {
        const uint32_t value = (io.read(kLink) & ~(3u | 1u << 8 | 3u << 23)) | 1u << 25;
        for (uint32_t bits : Few{0u, 2u, 0u, 1u}) io.write(kLink, value | bits);
    }
    bool pattern(unsigned number) const {
        io.write(kLink + 4, 0);
        io.write(kLink + 4, 1u << (number - 1));
        return wait(kLink + 0x40, 1u << (number + 2), 1u << (number + 2), 10);
    }
    bool levels(uint8_t level, uint8_t edges) {
        swing(state.rate, level, edges);
        const uint8_t value = uint8_t(level | edges << 3 | (level == 3 ? 4 : 0) | (edges == 3 ? 0x20 : 0));
        uint8_t all[4] = {value, value, value, value};
        return transfer(false, false, 0x103, all, state.lanes);
    }
    HdmiStep train(const DpRate &rate, unsigned lanes) {
        linkOff();
        state.rate = rate.kHz;
        state.lanes = uint8_t(lanes);
        (void)put(0x600, 1);
        io.sleep(2);
        HdmiStep step = pll(rate, lanes);
        if (step) return step;
        state.linkClock = true;                             // also when only a part of it comes on
        if (!source(kHdmiClocks + 0x823c, 3u << 8) || !clock(kHdmiClocks + 0x8080) || !clock(kHdmiClocks + 0x8084)) return kHdmiNoLinkClock;
        step = lanesOn(lanes);
        if (step) return step;
        configure();
        mainLink();
        set(kHdmiDp + 0x10, 0, 1);
        io.delay(1000);
        set(kHdmiDp + 0x10, 1, 0);
        configure();
        mainLink();
        if (!(io.read(kAux + 0x30) & 1)) auxOn();

        uint8_t link[2] = {sheng_dp_khz_to_bw_code(rate.kHz), uint8_t(lanes | (state.caps.enhanced_frame ? 0x80 : 0))};
        uint8_t coding[2] = {uint8_t(state.caps.downspread ? 0x10 : 0), 1}, now[6] = {}, level = 0, edges = 0;
        if (!transfer(false, false, 0x100, link, 2)) return kHdmiNoAnswer;
        (void)transfer(false, false, 0x107, coding, 2);
        // First the other side finds the clock ...
        (void)pattern(1);
        (void)put(0x102, 0x21);
        (void)levels(level, edges);
        bool good = false;
        for (unsigned i = 0, same = 0; i < 10 && same < 5 && !good; ++i) {
            io.delay(1000);
            if (!transfer(false, true, 0x202, now, 6)) break;
            good = sheng_dp_check_cr(now, uint8_t(lanes));
            if (good) break;
            const uint8_t wasLevel = level, wasEdges = edges;
            sheng_dp_adjust_levels(now, uint8_t(lanes), &level, &edges);
            same = level == wasLevel && edges == wasEdges ? same + 1 : 0;
            (void)levels(level, edges);
        }
        step = good ? kHdmiDone : kHdmiNoLock;
        // ... then the bits in it.
        if (good) {
            const unsigned number = state.caps.tps4_supported ? 4 : state.caps.tps3_supported ? 3 : 2;
            (void)pattern(number);
            (void)put(0x102, number == 4 ? 0x07 : 0x20 | number);
            (void)levels(level, edges);
            const unsigned ms = state.dpcd[14] & 0x7f ? (state.dpcd[14] & 0x7f) * 4 : 4;
            good = false;
            for (unsigned i = 0; i < 6 && !good; ++i) {
                io.sleep(ms);
                if (!transfer(false, true, 0x202, now, 6) || !sheng_dp_check_cr(now, uint8_t(lanes))) break;
                good = sheng_dp_check_eq(now, uint8_t(lanes));
                if (good) break;
                sheng_dp_adjust_levels(now, uint8_t(lanes), &level, &edges);
                (void)levels(level, edges);
            }
            if (!good) step = kHdmiNoEven;
        }
        (void)put(0x102, 0);
        io.write(kLink + 4, 0);
        io.delay(1000);
        state.linked = good;
        return step;
    }
    void auxOn() const {
        io.write(kHdmiDp + 0x20, 0);
        io.write(kHdmiDp + 0x24, 0);
        io.write(kAux + 0x0c, 0);
        io.write(kAux + 0x18, 0x00010013);
        io.write(kAux + 0x1c, 0x03e800fa);
        io.write(kAux + 0x20, 0x01f407d0);
        io.write(kAux + 0x00, 1);
        io.write(kAux + 0x3c, 0xffff);
        io.write(kAux + 0x40, 0xffff);
        auxReset();
        set(kAux + 0x30, 0, 1);
    }

    bool pixels(uint32_t kHz) {
        // Two pixels with each tick, from what the PHY makes.
        uint32_t m = 1, n = 1;
        sheng_dp_rational_approx(kHz / 2, state.rate == 162000 ? 810000 : 1350000, 0xffff, 0xffff, &m, &n);
        const uint32_t at = kHdmiClocks + 0x8258;
        io.write(at + 8, m < n ? m : 0);
        io.write(at + 12, m < n ? ~(n - m) & 0xffff : 0);
        io.write(at + 16, m < n ? ~n & 0xffff : 0);
        state.pixelClock = true;
        return source(at, 6u << 8 | (m < n ? 2u << 12 : 0)) && clock(kHdmiClocks + 0x8078);
    }
    HdmiStep stream(const ShengDpTiming &m) {
        ShengDpTuParams unit;
        if (!sheng_dp_calc_tu(&m, state.rate, state.lanes, &unit)) return kHdmiBadMode;
        if (!pixels(m.pixel_clock_khz)) return kHdmiNoPixelClock;
        io.write(kStream + 0x7c, 0);
        configure();
        io.write(kLink + 0x10, unit.mvid);
        io.write(kLink + 0x18, unit.nvid);
        const uint32_t left = m.h_blank - m.h_front_porch, top = m.v_blank - m.v_front_porch;       // from the start of a sync to the picture
        io.write(kLink + 0x1c, uint32_t(m.v_active + m.v_blank) << 16 | uint32_t(m.h_active + m.h_blank));
        io.write(kLink + 0x20, top << 16 | left);
        io.write(kLink + 0x24, uint32_t(m.v_sync_neg) << 31 | uint32_t(m.v_sync_width) << 16 | uint32_t(m.h_sync_neg) << 15 | m.h_sync_width);
        io.write(kLink + 0x28, uint32_t(m.v_active) << 16 | m.h_active);
        io.write(kLink + 0x30, unit.valid_boundary);
        io.write(kLink + 0x4c, unit.tu_size - 1);
        io.write(kLink + 0x34, unit.valid_boundary2);
        io.write(kStream + 0x88, io.read(kLink) >> 8 & 1);
        set(kStream + 0x14, 0, 1u << 4);
        io.write(kStream + 0x60, 0);
        io.write(kStream + 0x00, 0);
        set(kStream + 0x10, 1, 0x100);
        set(kLink, 3u << 23, 1u | 1u << 25);
        return kHdmiDone;
    }
    void pipe(uint32_t base, uint32_t x, uint32_t width, uint32_t address, uint32_t stride, bool black, bool all) const {
        const uint32_t panel = kHdmiMdss + SHENG_DPU_VIG0;
        const uint32_t fetch = io.read(panel + 0x48) & ~(7u << 18);
        ShengDpSsppFrameRegs r;
        if (!sheng_dp_compute_sspp_frame(x, x, width, state.plan.height, state.plan.width, state.plan.height, address, stride, black, nullptr,
                                         SHENG_DPU_UBWC_DEFAULT_HBB, fetch ? fetch : SHENG_DPU_FETCH_CFG_RESET, &r)) return;
        const uint32_t at = kHdmiMdss + base;
        if (all) {
            io.write(at + 0x00, r.src_size);
            io.write(at + 0x04, r.src_img_size);
            io.write(at + 0x08, r.src_xy);
            io.write(at + 0x0c, r.out_size);
            io.write(at + 0x10, r.out_xy);
            io.write(at + 0x18, 0);
            io.write(at + 0x1c, 0);
            io.write(at + 0x20, 0);
            io.write(at + 0x28, 0);
            io.write(at + 0x30, r.src_format);
            io.write(at + 0x34, r.unpack_pattern);
            io.write(at + 0x3c, 0);
            io.write(at + 0x44, 0);
            io.write(at + 0x48, r.fetch_config);
            for (uint32_t part : Few{0x100u, 0x110u, 0x120u}) {
                io.write(at + part, 0);
                io.write(at + part + 4, 0);
                io.write(at + part + 8, r.pe_req_size);
            }
            // How urgent its reads are: what the firmware chose for the panel.
            const uint32_t danger = io.read(panel + 0x60), safe = io.read(panel + 0x64);
            io.write(at + 0x60, danger ? danger : 0x3ffff);
            io.write(at + 0x64, safe ? safe : 0xfe00);
            for (uint32_t same : Few{0x6cu, 0x74u, 0x78u, 0x134u, 0x330u}) io.write(at + same, io.read(panel + same));
            io.write(at + 0xb4, 0);
            io.write(at + 0x170, 0);
        }
        io.write(at + 0x14, r.src0_addr);
        io.write(at + 0x24, r.ystride0);
        io.write(at + 0x38, r.op_mode);
    }

public:
    HdmiState state = {};
    explicit HdmiLink(Io &i) : io(i) { state.order = SHENG_DP_LANE_MAP_STRAIGHT; }

    bool plugged() const { return io.read(kHdmiTlmm + 0x1000 * kHdmiPin + 4) & 1; }
    uint32_t frames() const { return io.read(kOut + 0xac); }
    uint32_t line() const { return io.read(kOut + 0xb0); }
    bool waiting() const { return io.read(kControl + 0x18) & (SHENG_DPU_FLUSH_DMA4 | SHENG_DPU_FLUSH_DMA5); }      // a new picture has not reached the screen yet

    // Power and clocks up to the point where the other side can be asked. The supplies are on already.
    HdmiStep start() {
        const uint32_t gcc = kHdmiGcc, com = kHdmiPhy;
        set(kHdmiTcsr + 0x15124, 0, 1);
        if (io.read(gcc + 0xa3024) & 1) set(gcc + 0xa3024, 1, 0);
        if (!wait(gcc + 0xa3028, 1u << 16, 1u << 16, 10)) return kHdmiNoPower;
        set(gcc + 0xa3000, 0, 1);
        set(gcc + 0xa3010, 0, 1);
        (void)io.read(gcc + 0xa3010);
        io.delay(200);
        set(gcc + 0xa3000, 1, 0);
        set(gcc + 0xa3010, 1, 0);
        (void)io.read(gcc + 0xa3010);
        io.delay(200);
        if (!source(gcc + 0xa2074, 0) || !clock(gcc + 0xa2060) || !clock(gcc + 0xa2064)) return kHdmiNoClock;
        (void)clock(gcc + 0xa2068, false);
        (void)clock(gcc + 0x110d8, false);
        if (!(io.read(kHdmiClocks + 0x9000) >> 31)) return kHdmiNoDisplayPower;         // the panel's, and on as long as it shows a picture
        // qmp_combo_com_init: DisplayPort on all lanes
        set(com + 0x08, 0, 1);
        set(com + 0x1c, 0, 0x3f);
        io.write(com + 0x10, 2);
        io.write(com + 0x00, 2);
        set(com + 0x1c, 3, 0);
        set(com + 0x0c, 3, 0);
        set(com + 0x04, 1, 0);
        set(kHdmiPhy + 0x1440, 0, 1);
        state.on = true;
        if (!source(kHdmiClocks + 0x8288, 0) || !clock(kHdmiClocks + 0x8090)) return kHdmiNoClock;
        io.write(kHdmiDp + 0x14, 5);
        io.delay(1000);
        io.write(kHdmiDp + 0x14, 0);
        io.write(kLanes + 0x18, 0x67);
        io.write(kSerdes + 0xdc, 0x17);
        for (unsigned i = 0; i < 10; ++i) io.write(kLanes + 0x20 + 4 * i, kDpAux[i]);
        io.write(kLanes + 0x54, 0x1f);
        auxOn();
        return kHdmiDone;
    }
    // Who is there: first the HDMI chip, and through it the screen.
    HdmiStep ask() {
        state.edidBytes = 0;
        if (!transfer(false, true, 0, state.dpcd, 16, false, 12) || !sheng_dp_dpcd_parse(state.dpcd, &state.caps)) return kHdmiNoAnswer;
        (void)put(0x600, 1);
        io.sleep(5);
        (void)transfer(false, true, 0x200, &state.sinks, 1);
        for (unsigned i = 0, count = 1; i < count && i < 4; ++i) {
            if (!block(i, state.edid + 128 * i) && !block(i, state.edid + 128 * i)) break;
            state.edidBytes += 128;
            if (!i) count += state.edid[126];
        }
        return sheng_dp_edid_parse(state.edid, state.edidBytes, &state.info) ? kHdmiDone : kHdmiNoPicture;
    }
    // The slowest link that carries the mode, and faster ones or the other order of the lanes when that fails.
    HdmiStep link(const ShengDpTiming &mode) {
        HdmiStep step = kHdmiBadMode;
        const unsigned lanes = state.caps.max_lanes >= 4 ? 4 : 2;
        for (unsigned turn = 0; turn < 2; ++turn) {
            for (const DpRate &rate : kDpRates) {
                if (rate.kHz > state.caps.max_link_rate_khz || mode.pixel_clock_khz > sheng_dp_max_pclk_for_link(rate.kHz, uint8_t(lanes))) continue;
                step = train(rate, lanes);
                if (step == kHdmiDone) return step;
            }
            state.order ^= 0xff;
        }
        return step;
    }
    // False when the screen has lost the link.
    bool alive() {
        uint8_t now[6] = {};
        return state.linked && transfer(false, true, 0x202, now, 6) && sheng_dp_check_eq(now, state.lanes);
    }

    // The way of a picture: DMA pipes 4 and 5 > mixers 4 and 5 > INTF_6.
    HdmiStep show(const ShengDpTiming &mode, uint32_t address, uint32_t stride, bool black) {
        if (!state.linked || !sheng_dp_dpu_plan_mode(&mode, &state.plan)) return kHdmiBadMode;
        const HdmiStep step = stream(mode);
        if (step) return step;
        const ShengDpDpuPlan &p = state.plan;
        const uint32_t m = kHdmiMdss, both = p.dual_lm ? 0x22 : 2;
        io.write(kOut, 0);
        pipe(SHENG_DPU_DMA4, 0, p.slice_left, address, stride, black, true);
        if (p.dual_lm) pipe(SHENG_DPU_DMA5, p.slice_left, p.slice_right, address, stride, black, true);
        for (unsigned i = 0; i < 2; ++i) {
            const uint32_t mixer = m + (i ? SHENG_DPU_LM5 : SHENG_DPU_LM4);
            const bool used = !i || p.dual_lm;
            io.write(mixer, used && i ? 1u << 31 : 0);
            io.write(mixer + 4, used ? p.height << 16 | (i ? p.slice_right : p.slice_left) : 0);
            io.write(mixer + 8, 0);
            io.write(mixer + 0x10, 0);
            io.write(mixer + 0x24, 0x00ff0000);
            io.write(mixer + 0x20, 0x400);
        }
        io.write(m + SHENG_DPU_PP4 + 0xe0, 0);
        io.write(m + SHENG_DPU_PP5 + 0xe0, 0);
        io.write(m + SHENG_DPU_MERGE3D2, 0);
        io.write(m + SHENG_DPU_MERGE3D2 + 4, p.dual_lm ? 3 : 0);

        const struct { uint16_t at; uint32_t value; } out[] = {
            {0x25c, 0x000f0004}, {0x08, p.hsync_ctl}, {0x0c, p.vsync_per_f0}, {0x14, p.vsync_pw_f0}, {0x3c, p.disp_hctl}, {0x1c, p.disp_vstart_f0},
            {0x24, p.disp_vend_f0}, {0x40, p.disp_hctl}, {0x2c, p.act_vstart_f0}, {0x34, p.act_vend_f0}, {0x44, 0}, {0x48, 0}, {0x4c, 0},
            {0x50, p.pol_ctl}, {0xa8, 3}, {0x04, 3u << 29}, {0x90, 0x2100}, {0x60, 0x11}, {0x64, p.disp_hctl}, {0x68, 0}};
        for (const auto &v : out) io.write(kOut + v.at, v.value);

        io.write(kControl + 0x14, 0xf0000000);
        for (uint32_t at : Few{0xe8u, 0xecu, 0xf0u, 0x50u, 0x80u, 0xb0u, 0x54u, 0x84u, 0xb4u}) io.write(kControl + at, 0);
        io.write(kControl + 0xe4, p.merge_3d_active);
        io.write(kControl + 0xf4, kOutBit);
        io.write(kControl + 0x134, kOutBit);
        io.write(kControl + 0xfc, p.fetch_pipe_active);
        io.write(kControl + 0x10, 1u << 24);
        io.write(kControl + 0xc8, both);
        io.write(kControl + 0x24, p.dual_lm ? 1u << 24 : 0);
        io.write(kControl + 0xcc, p.dual_lm ? both : 0);
        io.write(kControl + 0x100, 1u << 2);
        io.write(kControl + 0x110, kOutBit);
        io.write(kControl + 0x128, kOutBit);
        io.write(kControl + 0x18, p.ctl_flush_start | SHENG_DPU_FLUSH_MERGE3D | SHENG_DPU_FLUSH_LM5 | SHENG_DPU_FLUSH_DMA5);
        io.write(kControl + 0x1c, 1);
        io.write(kOut, 1);
        state.showing = true;
        state.mode = mode;
        io.sleep(2);
        io.write(kLink + 4, 0);
        io.delay(200);
        io.write(kLink + 4, 1u << 7);
        const bool sent = wait(kLink + 0x40, 1, 1, 100);
        state.ready = io.read(kLink + 0x40);
        return sent ? kHdmiDone : kHdmiNoStream;
    }
    void flip(uint32_t address, uint32_t stride, bool black) const {
        if (!state.showing) return;
        pipe(SHENG_DPU_DMA4, 0, state.plan.slice_left, address, stride, black, false);
        if (state.plan.dual_lm) pipe(SHENG_DPU_DMA5, state.plan.slice_left, state.plan.slice_right, address, stride, black, false);
        io.write(kControl + 0x18, state.plan.ctl_flush_flip);
    }

    // Everything off again, each part while the clock that it needs still runs.
    void linkOff() {
        const uint32_t m = kHdmiMdss;
        if (state.showing) {
            io.write(kLink + 4, 1u << 8);
            io.sleep(2);
            io.write(kOut, 0);
            io.sleep(20);
            io.write(m + SHENG_DPU_MERGE3D2 + 4, 0);
            io.write(m + SHENG_DPU_LM5, 0);
            for (uint32_t at : Few{0x10u, 0x24u, 0xc8u, 0xccu, 0xfcu, 0xe4u, 0xf4u, 0x134u}) io.write(kControl + at, 0);
            io.write(kControl + 0x100, 1u << 2);
            io.write(kControl + 0x110, kOutBit);
            io.write(kControl + 0x18, SHENG_DPU_FLUSH_DMA4 | SHENG_DPU_FLUSH_DMA5 | SHENG_DPU_FLUSH_LM4 | SHENG_DPU_FLUSH_LM5 | SHENG_DPU_FLUSH_MERGE3D |
                                      SHENG_DPU_FLUSH_INTF | SHENG_DPU_FLUSH_CTL);
            io.write(kOut + 0x25c, 0x000f000f);
            state.showing = false;
        }
        if (state.pixelClock) {
            io.write(kStream + 0x10, 0);
            clockOff(kHdmiClocks + 0x8078);
            (void)source(kHdmiClocks + 0x8258, 0);
            state.pixelClock = false;
        }
        if (state.linkClock) {
            io.write(kLink + 4, 1u << 8);
            io.sleep(2);
            set(kLink, 1, 0);
            io.write(kLink + 4, 0);
            clockOff(kHdmiClocks + 0x8084);
            clockOff(kHdmiClocks + 0x8080);
            (void)source(kHdmiClocks + 0x823c, 0);
            state.linkClock = false;
        }
        if (state.on) {
            io.write(kLanes + 0x10, 0);
            io.delay(100);
            io.write(kLanes + 0x18, 0x67);
        }
        state.linked = false;
    }
    void stop() {
        linkOff();
        if (!state.on) return;
        clockOff(kHdmiClocks + 0x8090);
        io.write(kLanes + 0x18, 2);
        set(kHdmiPhy + 0x08, 1, 0);
        state.on = false;
    }
};

// What a screen shows first: the size that it asks for, if this link and the display controller's clock carry it. A 4K screen asks for 60
// pictures a second, which takes more than that clock is known to do, so then the largest size with at least 50, before 4K with 30.
inline constexpr uint32_t kHdmiMostKHz = 300000;
inline bool hdmiFits(const ShengDpTiming &m, const ShengDpDpcdCaps &caps)
{
    const uint32_t most = sheng_dp_max_pclk_for_link(caps.max_link_rate_khz, caps.max_lanes >= 4 ? 4 : 2);
    return m.h_active >= 640 && m.h_active <= 3840 && !(m.h_active & 1) && m.v_active >= 480 && m.v_active <= 2160 &&
           m.pixel_clock_khz <= kHdmiMostKHz && m.pixel_clock_khz <= most;
}
inline unsigned hdmiModes(const ShengDpEdidInfo &info, const ShengDpDpcdCaps &caps, ShengDpTiming *to, unsigned &best)
{
    unsigned count = 0;
    uint64_t most = 0;
    best = 0;
    for (unsigned i = 0; i < info.mode_count; ++i) {
        const ShengDpTiming &m = info.modes[i];
        if (!hdmiFits(m, caps)) continue;
        const uint64_t score = (m.refresh_hz >= 50 ? 1ull << 41 : 0) + (m.preferred ? 1ull << 40 : 0) + uint64_t(m.h_active) * m.v_active * 256 + m.refresh_hz;
        if (score > most) {
            most = score;
            best = count;
        }
        to[count++] = m;
    }
    return count;
}

}
