// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "ShengDpCore.h"

// The A14's HDMI socket: display controller > DisplayPort controller 2 > the third USB-C PHY, which only does DisplayPort here > a PS185
// chip that makes HDMI of it. And the second USB-C port, where a dock or a screen takes DisplayPort: controller 1 > the second USB-C PHY > a PS8833
// (A14UsbFast.h). One of the two at a time: both use the same pipes. After UniXNU-sheng's ShengDp.cpp, with the values of Linux: phy-qcom-qmp-combo.c (x1e80100_usb3dpphy_cfg),
// dispcc-x1e80100.c, gcc-x1e80100.c, dpu_9_2_x1e80100.h, hamoa.dtsi, x1-asus-zenbook-a14.dtsi. ShengDpCore.h is theirs, unchanged.
// The panel has controller 3, INTF_5 and the first pipes, which nothing here writes to. Without the hardware itself: tests/a14-hdmi.cpp.
// Io: read(address), write(address, value), sleep(ms), delay(us).
namespace a14 {

constexpr uint32_t kHdmiPin = 126;
constexpr uint32_t kHdmiPhy = 0x00fdf000, kHdmiDp = 0x0ae9a000, kPlugPhy = 0x00fda000, kPlugDp = 0x0ae98000, kHdmiClocks = 0x0af00000, kHdmiMdss = 0x0ae00000;
constexpr uint32_t kHdmiGcc = 0x00100000, kHdmiTcsr = 0x01fc0000, kHdmiTlmm = 0x0f100000;

// What differs between the two. The clock offsets count from kHdmiGcc and kHdmiClocks.
struct DpSocket {
    uint32_t phy, dp, out, outBit, dryBit;                  // PHY, controller, INTF and its bits in the flush registers and in the underruns
    uint32_t reference, power, phyReset, comReset;          // TCSR's reference clock, then GCC
    uint32_t auxSource, aux, comAux, pipe, throughPipe;
    uint32_t linkSource, linkFrom, link, linkPort;          // the display's clock controller
    uint32_t pixelSource, pixelFrom, pixel, wiresSource, wires;
};
constexpr DpSocket kHdmiSocket = {kHdmiPhy, kHdmiDp, 0x3b000, 1u << 6, 1u << 16, 0x15124, 0xa3024, 0xa3000, 0xa3010, 0xa2074, 0xa2060, 0xa2064, 0xa2068, 0x110d8,
                                  0x823c, 3, 0x8080, 0x8084, 0x8258, 6, 0x8078, 0x8288, 0x8090};
constexpr DpSocket kPlugSocket = {kPlugPhy, kPlugDp, 0x39000, 1u << 4, 1u << 20, 0x15120, 0x2a024, 0x2a000, 0x2a010, 0xa1074, 0xa1060, 0xa1064, 0xa1068, 0x2b0d8,
                                  0x8208, 2, 0x8064, 0x806c, 0x81d8, 4, 0x805c, 0x8224, 0x8074};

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

// The check byte of a byte in the head of a sound packet (msm_dp_utils_calculate_parity).
constexpr uint8_t dpCheck(uint8_t value)
{
    uint8_t x0 = 0, x1 = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t c = uint8_t((value >> 4 * i & 15) ^ x1), a = c & 1, b = c >> 1 & 1, d = c >> 2 & 1, e = c >> 3 & 1;
        x1 = uint8_t(x0 ^ ((a ^ e) | (a ^ b ^ e) << 1 | (b ^ d) << 2 | (d ^ e) << 3));
        x0 = uint8_t(e | (a ^ e) << 1 | b << 2 | d << 3);
    }
    return uint8_t(x1 | x0 << 4);
}
constexpr uint32_t dpPair(uint8_t a, uint8_t b) { return a | uint32_t(dpCheck(a)) << 8 | uint32_t(b) << 16 | uint32_t(dpCheck(b)) << 24; }

enum HdmiStep : int {
    kHdmiDone, kHdmiNoPower, kHdmiNoClock, kHdmiNoDisplayPower, kHdmiNoAnswer, kHdmiNoPicture, kHdmiNoPll, kHdmiNoLinkClock, kHdmiNoLanes,
    kHdmiNoLock, kHdmiNoEven, kHdmiNoPixelClock, kHdmiBadMode, kHdmiNoStream
};

struct HdmiState {
    bool on, linked, showing;               // the PHY has power, the link runs, the display controller sends pictures
    bool linkClock, pixelClock;
    uint8_t lanes, order, dpcd[16], edid[512], sinks;
    uint32_t edidBytes, rate, status, auxErrors, pll, common, phy, ready;
    uint32_t reads, refusals;               // how often the screen's description was begun, and every bit that such a read was refused with
    uint32_t refused, after;                // messages that got a no or a not now; what the next ones got, see look()
    uint32_t steps, busy;                   // what a dock has answered in the last look: 1 its data, 2 to wake up, 4 its screens, 8 a description;
                                            // and the bits at 0x44, the messages' own state
    ShengDpDpcdCaps caps;
    ShengDpEdidInfo info;
    ShengDpTiming mode;
    ShengDpDpuPlan plan;
};

template<class Io>
class HdmiLink {
    Io &io;
    const DpSocket *s = &kHdmiSocket;
    bool turned = false, shared = false;                    // the plug is upside down; two lanes are left to USB 3
    bool direct = false;                                    // screen's description: without a message that has nothing but the address, as Linux
    uint32_t serdes, lane, tx0, tx1, wire, main, streams, out;
    static constexpr uint32_t kControl = kHdmiMdss + SHENG_DPU_CTL1;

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
        for (uint32_t tx : Few{tx0, tx1}) {
            io.write(tx + 0x14, a | 0x20);
            io.write(tx + 0x0c, b | 0x20);
        }
    }

    static constexpr uint8_t kTuning[3] = {0x23, 0x1d, 0x13};           // how strong the messages are sent
    // One message to the other side, over the two wires beside the lanes. Answers how many bytes, or -1 no, -2 not now, -3 nothing came back.
    int message(bool i2c, bool in, uint32_t address, uint8_t *data, unsigned size, bool more) {
        if (const uint32_t old = io.read(s->dp + 0x20) & SHENG_DP_INTR_AUX_ALL) io.write(s->dp + 0x20, old << 1);
        const uint8_t head[4] = {uint8_t((address >> 16 & 15) | (in ? 0x10 : 0)), uint8_t(address >> 8), uint8_t(address), uint8_t(size - 1)};
        for (unsigned i = 0; i < 4 + (in ? 0 : size); ++i) io.write(wire + 0x34, uint32_t(i < 4 ? head[i] : data[i - 4]) << 8 | (i ? 0 : 1u << 31));
        io.write(wire + 0x38, 0);
        (void)io.read(lane + 0xe0);
        for (uint32_t value : Few{0x1fu, 0x9fu, 0u}) io.write(lane + 0x58, value);
        io.write(wire + 0x38, 0x200 | (i2c ? 0x100 | (direct ? 0x400 : 0) | (more ? 0x800 : 0) : 0));
        uint32_t answer = 0;
        for (unsigned i = 0; i < 2500 && !answer; ++i) {
            io.delay(20);
            answer = io.read(s->dp + 0x20) & SHENG_DP_INTR_AUX_ALL;
        }
        if (answer) io.write(s->dp + 0x20, answer << 1);
        set(wire + 0x38, 0x200, 0);
        state.status = answer;
        if (!answer || (answer & (SHENG_DP_INTR_TIMEOUT | SHENG_DP_INTR_AUX_ERR | SHENG_DP_INTR_WRONG_ADDR | SHENG_DP_INTR_WRONG_CNT))) {
            ++state.auxErrors;
            auxReset();
            return -3;
        }
        if (answer & (SHENG_DP_INTR_NACK_DEFER | SHENG_DP_INTR_I2C_DEFER | SHENG_DP_INTR_I2C_NACK)) {
            ++state.refused;
            return answer & (SHENG_DP_INTR_NACK_DEFER | SHENG_DP_INTR_I2C_DEFER) ? -2 : -1;
        }
        if (!(answer & SHENG_DP_INTR_AUX_DONE)) return -3;
        if (in) {
            io.write(wire + 0x34, 1u << 31 | 1);
            (void)io.read(wire + 0x34);
            for (unsigned i = 0; i < size; ++i) data[i] = uint8_t(io.read(wire + 0x34) >> 8);
        }
        return int(size);
    }
    bool transfer(bool i2c, bool in, uint32_t address, uint8_t *data, unsigned size, bool more = false, unsigned tries = 8) {
        for (unsigned i = 0; i < tries; ++i) {
            const int answer = message(i2c, in, address, data, size, more);
            if (answer == int(size)) return true;
            if (i2c) state.refusals |= state.status;
            if (answer != -3) {
                if (!state.after) look();
                auxReset();
            }
            if (answer == -3 && i % 2) io.write(lane + 0x24, kTuning[i / 2 % 3]);
            io.sleep(answer == -2 ? 1 : 2);
        }
        return false;
    }
    bool put(uint32_t address, uint8_t value) { return transfer(false, false, address, &value, 1); }
    bool dock() const { return s == &kPlugSocket; }
    // After one "not now" from a dock every later message is refused as well. For the log, the first one of each try is followed by a harmless
    // read (bit 0: it worked), and by one more after a reset of this side (bit 1). In a14-usb-72 neither worked.
    void look() {
        uint8_t byte = 0;
        const uint32_t was = state.status;
        const bool before = message(false, true, 0, &byte, 1, false) == 1;
        auxReset();
        const bool then = message(false, true, 0, &byte, 1, false) == 1;
        state.busy = io.read(wire + 0x44);
        state.after = 4u | (before ? 1 : 0) | (then ? 2 : 0);
        state.status = was;
    }
    // Docks may take their time (a14-usb-70: refused for two seconds and more, after a plug-in in either direction), so there the two ways of
    // asking take turns, later on with other strengths, with longer and longer rests, and once the dock's side is put to sleep and woken.
    bool patient(unsigned number) {
        uint8_t *const to = state.edid + 128 * number;
        const unsigned tries = dock() ? 6 : 2;
        for (unsigned i = 0; i < tries; ++i) {
            direct = dock() && !(i & 1);
            if (i > 2) io.write(lane + 0x24, kTuning[i % 3]);
            ++state.reads;
            const bool ok = block(number, to);
            if (!ok && dock()) {
                uint8_t none = 0;
                (void)transfer(true, false, 0x50, &none, 1, false, 1);      // ends what is left of the last one
                if (i == 2) {
                    (void)put(0x600, 2);
                    io.sleep(20);
                    (void)put(0x600, 1);
                }
                io.sleep(i + 1 < tries ? 20u << i : 0);
            }
            direct = false;
            if (ok) return true;
        }
        return false;
    }
    // macOS keeps one size and rate for each screen, and it knows a screen by its number. A dock has fewer rates than the HDMI socket, and
    // where the kept one is missing macOS drops the laptop's own scaling with it. So a screen on the USB-C port gets a number of its own.
    void own() {
        state.edid[15] ^= 0x40;
        state.edid[127] = uint8_t(state.edid[127] + (state.edid[15] & 0x40 ? -0x40 : 0x40));
    }
    void auxReset() const {
        set(wire + 0x30, 0, 2);
        io.delay(1000);
        set(wire + 0x30, 2, 0);
    }
    bool block(unsigned number, uint8_t *to, unsigned most = 0) {
        for (unsigned at = 0; at < 128; at += 16) {
            uint8_t part = uint8_t(number / 2), offset = uint8_t((number & 1) * 128 + at);
            const unsigned tries = most ? most : dock() ? 16 : 8;
            if (part && !transfer(true, false, 0x30, &part, 1, true, tries)) return false;
            if (!transfer(true, false, 0x50, &offset, 1, true, tries) || !transfer(true, true, 0x50, to + at, 16, false, tries)) return false;
        }
        return sheng_dp_edid_checksum_ok(to);
    }

    // The order of Linux's qmp_v4_configure_dp_phy, up to where the PHY makes a clock.
    HdmiStep pll(const DpRate &rate, unsigned lanes) {
        io.write(lane + 0x14, 0x0f);
        for (const DpValue &v : kDpSerdes) io.write(serdes + v.at, v.value);
        for (unsigned i = 0; i < 14; ++i) io.write(serdes + kDpRateAt[i], rate.values[i]);
        for (uint32_t tx : Few{tx0, tx1}) for (const DpValue &v : kDpTx) io.write(tx + v.at, v.value);
        io.write(lane + 0x18, 0x01 | 0x04 | 0x20 | 0x40 | (lanes == 4 || !turned ? 0x10 : 0) | (lanes == 4 || turned ? 0x08 : 0));
        io.write(lane + 0x1c, turned ? 0x4c : 0x5c);
        io.write(lane + 0x24, 0x13);
        io.write(lane + 0x28, 0xa4);
        io.write(lane + 0x78, 0x05);
        io.write(lane + 0x9c, 0x05);
        io.write(lane + 0x70, rate.divide);
        for (uint32_t value : Few{0x01, 0x05, 0x01, 0x09}) io.write(lane + 0x10, value);
        io.write(serdes + 0x118, 0x20);
        const bool ready = wait(serdes + 0x1f8, 1, 1, 10) && wait(serdes + 0x1d0, 3, 3, 10);
        state.pll = io.read(serdes + 0x1f8);
        state.common = io.read(serdes + 0x1d0);
        if (!ready) return kHdmiNoPll;
        io.write(lane + 0x10, 0x19);
        const bool locked = wait(lane + 0xe4, 3, 3, 10);
        state.phy = io.read(lane + 0xe4);
        return locked ? kHdmiDone : kHdmiNoPll;
    }
    // ... and the rest, once the controller runs on that clock.
    HdmiStep lanesOn(unsigned lanes) {
        io.write(tx0 + 0x4c, 0x10);
        io.write(tx0 + 0x48, lanes == 4 || turned ? 0x3f : 0x15);
        io.write(tx1 + 0x4c, 0x10);
        io.write(tx1 + 0x48, lanes == 4 || !turned ? 0x3f : 0x15);
        io.write(lane + 0x10, 0x18);
        io.delay(2000);
        io.write(lane + 0x10, 0x19);
        const bool ready = wait(lane + 0xe4, 2, 2, 10);
        state.phy = io.read(lane + 0xe4);
        if (!ready) return kHdmiNoLanes;
        for (uint32_t tx : Few{tx0, tx1}) io.write(tx + 0x50, 0x0a);
        swing(state.rate, 0, 0);
        return kHdmiDone;
    }

    void configure() const {
        io.write(main + 0x38, state.order);
        io.write(main + 0x54, 0x2000);
        io.write(main + 0x180, 0);
        // a quarter of the link clock, lanes, whole pictures, a fixed ratio of the clocks, 8 bits
        io.write(main + 0x08, 2u << 13 | uint32_t(state.lanes - 1) << 4 | (state.caps.enhanced_frame ? 1u << 6 : 0) | 1u << 8 | 7);
        io.write(main + 0x2c, 0x21);
        set(main + 0x44, 0x1f, state.lanes == 4 ? 5 : state.lanes == 2 ? 8 : 14);
    }
    void mainLink() const {
        const uint32_t value = (io.read(main) & ~(3u | 1u << 8 | 3u << 23)) | 1u << 25;
        for (uint32_t bits : Few{0u, 2u, 0u, 1u}) io.write(main, value | bits);
    }
    bool pattern(unsigned number) const {
        io.write(main + 4, 0);
        io.write(main + 4, 1u << (number - 1));
        return wait(main + 0x40, 1u << (number + 2), 1u << (number + 2), 10);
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
        if (!source(kHdmiClocks + s->linkSource, s->linkFrom << 8) || !clock(kHdmiClocks + s->link) || !clock(kHdmiClocks + s->linkPort)) return kHdmiNoLinkClock;
        step = lanesOn(lanes);
        if (step) return step;
        configure();
        mainLink();
        set(s->dp + 0x10, 0, 1);
        io.delay(1000);
        set(s->dp + 0x10, 1, 0);
        configure();
        mainLink();
        if (!(io.read(wire + 0x30) & 1)) auxOn();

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
        io.write(main + 4, 0);
        io.delay(1000);
        state.linked = good;
        return step;
    }
    void auxOn() const {
        io.write(s->dp + 0x20, 0);
        io.write(s->dp + 0x24, 0);
        io.write(wire + 0x0c, 0);
        io.write(wire + 0x18, 0x00010013);
        io.write(wire + 0x1c, 0x03e800fa);
        io.write(wire + 0x20, 0x01f407d0);
        io.write(wire + 0x00, 1);
        io.write(wire + 0x3c, 0xffff);
        io.write(wire + 0x40, 0xffff);
        auxReset();
        set(wire + 0x30, 0, 1);
    }

    bool pixels(uint32_t kHz) {
        // Two pixels with each tick, from what the PHY makes.
        uint32_t m = 1, n = 1;
        sheng_dp_rational_approx(kHz / 2, state.rate == 162000 ? 810000 : 1350000, 0xffff, 0xffff, &m, &n);
        const uint32_t at = kHdmiClocks + s->pixelSource;
        io.write(at + 8, m < n ? m : 0);
        io.write(at + 12, m < n ? ~(n - m) & 0xffff : 0);
        io.write(at + 16, m < n ? ~n & 0xffff : 0);
        state.pixelClock = true;
        return source(at, s->pixelFrom << 8 | (m < n ? 2u << 12 : 0)) && clock(kHdmiClocks + s->pixel);
    }
    HdmiStep stream(const ShengDpTiming &m) {
        ShengDpTuParams unit;
        if (!sheng_dp_calc_tu(&m, state.rate, state.lanes, &unit)) return kHdmiBadMode;
        if (!pixels(m.pixel_clock_khz)) return kHdmiNoPixelClock;
        io.write(streams + 0x7c, 0);
        configure();
        io.write(main + 0x10, unit.mvid);
        io.write(main + 0x18, unit.nvid);
        const uint32_t left = m.h_blank - m.h_front_porch, top = m.v_blank - m.v_front_porch;       // from the start of a sync to the picture
        io.write(main + 0x1c, uint32_t(m.v_active + m.v_blank) << 16 | uint32_t(m.h_active + m.h_blank));
        io.write(main + 0x20, top << 16 | left);
        io.write(main + 0x24, uint32_t(m.v_sync_neg) << 31 | uint32_t(m.v_sync_width) << 16 | uint32_t(m.h_sync_neg) << 15 | m.h_sync_width);
        io.write(main + 0x28, uint32_t(m.v_active) << 16 | m.h_active);
        io.write(main + 0x30, unit.valid_boundary);
        io.write(main + 0x4c, unit.tu_size - 1);
        io.write(main + 0x34, unit.valid_boundary2);
        io.write(streams + 0x88, io.read(main) >> 8 & 1);
        set(streams + 0x14, 0, 1u << 4);
        io.write(streams + 0x60, 0);
        io.write(streams + 0x00, 0);
        set(streams + 0x10, 1, 0x100);
        set(main, 3u << 23, 1u | 1u << 25);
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
    explicit HdmiLink(Io &i) : io(i) { use(kHdmiSocket); }
    // Only while everything is off.
    void use(const DpSocket &socket, bool upsideDown = false, bool withUsb = false) {
        s = &socket;
        turned = upsideDown;
        shared = withUsb;
        serdes = s->phy + 0x2000;
        lane = s->phy + 0x2200;
        tx0 = s->phy + 0x400;
        tx1 = s->phy + 0xa00;
        wire = s->dp + 0x200;
        main = s->dp + 0x400;
        streams = s->dp + 0x1000;
        out = kHdmiMdss + s->out;
        state.order = SHENG_DP_LANE_MAP_STRAIGHT;
    }

    bool plugged() const { return io.read(kHdmiTlmm + 0x1000 * kHdmiPin + 4) & 1; }
    uint32_t frames() const { return io.read(out + 0xac); }
    uint32_t line() const { return io.read(out + 0xb0); }
    bool waiting() const { return io.read(kControl + 0x18) & (SHENG_DPU_FLUSH_DMA4 | SHENG_DPU_FLUSH_DMA5); }      // a new picture has not reached the screen yet

    // Power and clocks up to the point where the other side can be asked. The supplies are on already.
    HdmiStep start() {
        const uint32_t gcc = kHdmiGcc, com = s->phy;
        set(kHdmiTcsr + s->reference, 0, 1);
        if (io.read(gcc + s->power) & 1) set(gcc + s->power, 1, 0);
        if (!wait(gcc + s->power + 4, 1u << 16, 1u << 16, 10)) return kHdmiNoPower;
        set(gcc + s->phyReset, 0, 1);
        set(gcc + s->comReset, 0, 1);
        (void)io.read(gcc + s->comReset);
        io.delay(200);
        set(gcc + s->phyReset, 1, 0);
        set(gcc + s->comReset, 1, 0);
        (void)io.read(gcc + s->comReset);
        io.delay(200);
        if (!source(gcc + s->auxSource, 0) || !clock(gcc + s->aux) || !clock(gcc + s->comAux)) return kHdmiNoClock;
        (void)clock(gcc + s->pipe, false);
        (void)clock(gcc + s->throughPipe, false);
        if (!(io.read(kHdmiClocks + 0x9000) >> 31)) return kHdmiNoDisplayPower;         // the panel's, and on as long as it shows a picture
        // qmp_combo_com_init: DisplayPort on all lanes, or on two of them. USB 3 stays asleep then, but its half may not be held in reset.
        set(com + 0x08, 0, 1);
        set(com + 0x1c, 0, 0x3f);
        io.write(com + 0x10, 2 | uint32_t(turned));
        io.write(com + 0x00, 2 | uint32_t(shared));
        set(com + 0x1c, shared ? 0xf : 3, 0);
        set(com + 0x0c, 3, 0);
        set(com + 0x04, 1, 0);
        set(s->phy + 0x1440, 0, 1);
        state.on = true;
        if (!source(kHdmiClocks + s->wiresSource, 0) || !clock(kHdmiClocks + s->wires)) return kHdmiNoClock;
        io.write(s->dp + 0x14, 5);
        io.delay(1000);
        io.write(s->dp + 0x14, 0);
        io.write(lane + 0x18, 0x67);
        io.write(serdes + 0xdc, 0x17);
        for (unsigned i = 0; i < 10; ++i) io.write(lane + 0x20 + 4 * i, kDpAux[i]);
        io.write(lane + 0x54, 0x1f);
        auxOn();
        return kHdmiDone;
    }
    // Who is there: first the HDMI chip, and through it the screen.
    HdmiStep ask() {
        state.edidBytes = state.reads = state.refusals = state.refused = state.after = 0;
        state.sinks = 0;
        if (!transfer(false, true, 0, state.dpcd, 16, false, 12) || !sheng_dp_dpcd_parse(state.dpcd, &state.caps)) return kHdmiNoAnswer;
        if (shared && state.caps.max_lanes > 2) state.caps.max_lanes = 2;
        (void)put(0x600, 1);
        io.sleep(5);
        (void)transfer(false, true, 0x200, &state.sinks, 1);
        for (unsigned i = 0, count = 1; i < count && i < 4; ++i) {
            if (!patient(i)) break;
            state.edidBytes += 128;
            if (!i) count += state.edid[126];
        }
        if (dock() && state.edidBytes) own();
        return sheng_dp_edid_parse(state.edid, state.edidBytes, &state.info) ? kHdmiDone : kHdmiNoPicture;
    }
    // For a dock that says that a screen is there and never hands over its description: the one from before, or else a plain screen, which
    // every monitor can be. Linux shows a picture then as well.
    bool assume(const uint8_t *known, uint32_t bytes) {
        memset(state.edid, 0, sizeof state.edid);
        if (known && bytes >= 128 && bytes <= sizeof state.edid) memcpy(state.edid, known, bytes);
        else {
            static constexpr uint8_t head[26] = {0, 255, 255, 255, 255, 255, 255, 0, 0x55, 0xcb, 1, 0, 0, 0, 0, 0x40, 1, 30, 1, 3, 0x80, 60, 34, 120, 2, 0};
            static constexpr uint8_t rest[36] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e,       // 1080p60
                                                 0, 0, 0, 0xfc, 0, 'U', 'S', 'B', '-', 'C', '\n', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
            memcpy(state.edid, head, sizeof head);
            memcpy(state.edid + 54, rest, sizeof rest);
            bytes = 128;
            uint8_t sum = 0;
            for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + state.edid[i]);
            state.edid[127] = uint8_t(-sum);
        }
        state.edidBytes = bytes;
        return sheng_dp_edid_parse(state.edid, bytes, &state.info);
    }
    // The same for a dock, once and quickly, so that it can be asked often without a flood of messages.
    HdmiStep look(bool rouse, bool otherWay) {
        state.edidBytes = state.reads = state.refusals = state.refused = state.after = state.steps = state.busy = 0;
        state.sinks = 0;
        if (!transfer(false, true, 0, state.dpcd, 16, false, 4) || !sheng_dp_dpcd_parse(state.dpcd, &state.caps)) return kHdmiNoAnswer;
        state.steps = 1;
        if (shared && state.caps.max_lanes > 2) state.caps.max_lanes = 2;
        if (rouse) {
            uint8_t on = 1;
            if (transfer(false, false, 0x600, &on, 1, false, 2)) state.steps |= 2;
            io.sleep(5);
        }
        if (!transfer(false, true, 0x200, &state.sinks, 1, false, 2)) return kHdmiNoPicture;
        state.steps |= 4;
        direct = otherWay;
        for (unsigned i = 0, count = 1; i < count && i < 4; ++i) {
            ++state.reads;
            if (!block(i, state.edid + 128 * i, 4) && !block(i, state.edid + 128 * i, 4)) break;
            state.edidBytes += 128;
            if (!i) count += state.edid[126];
        }
        direct = false;
        if (!state.edidBytes) return kHdmiNoPicture;
        state.steps |= 8;
        own();
        return sheng_dp_edid_parse(state.edid, state.edidBytes, &state.info) ? kHdmiDone : kHdmiNoPicture;
    }
    // What this side's part looks like, to compare a plug-in that works with one that does not. to: kWords values and their addresses.
    static constexpr unsigned kWords = 368;
    unsigned picture(uint32_t *to, uint32_t *where) const {
        const struct { uint32_t at, words; } parts[] = {
            {s->phy, 16}, {s->phy + 0x400, 64}, {s->phy + 0xa00, 64}, {serdes, 128}, {lane, 64}, {s->dp, 8}, {wire, 13}, {kHdmiTcsr + s->reference, 1},
            {kHdmiGcc + s->power, 2}, {kHdmiGcc + s->auxSource, 2}, {kHdmiGcc + s->aux, 1}, {kHdmiGcc + s->comAux, 1}, {kHdmiGcc + s->throughPipe, 1},
            {kHdmiClocks + s->wiresSource, 2}, {kHdmiClocks + s->wires, 1}};
        unsigned n = 0;
        for (const auto &p : parts) for (uint32_t i = 0; i < p.words && n < kWords; ++i) {
            where[n] = p.at + 4 * i;
            to[n++] = io.read(p.at + 4 * i);
        }
        return n;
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
    // The HDMI chip's words about its socket: the kind, and the most that it can send.
    void chip(uint8_t (&to)[4]) { if (!(state.dpcd[5] & 0x10) || !transfer(false, true, 0x80, to, 4)) to[0] = to[1] = to[2] = to[3] = 0; }
    // Bits that came out wrong on the lanes since the last call. It counts by itself, and starts again when it is read.
    uint32_t errors() {
        uint8_t now[8] = {};
        if (!state.linked || !transfer(false, true, 0x210, now, 8)) return 0;
        uint32_t sum = 0;
        for (unsigned i = 0; i < state.lanes; ++i) if (now[2 * i + 1] & 0x80) sum += now[2 * i] | (now[2 * i + 1] & 0x7f) << 8;
        return sum;
    }
    // The clock of the display controller itself, in kHz, as the firmware set it for the panel, or 0. It is only read: it needs a voltage that
    // is the panel's too. dispcc-x1e80100.c: source 1 is PLL 0, 4 is PLL 1, 6 half of that.
    uint32_t displayKHz() const {
        const uint32_t config = io.read(kHdmiClocks + 0x80e0), from = config >> 8 & 7, divide = (config & 31) ? (config & 31) + 1 : 2;
        if (config >> 12 & 3 || (from != 1 && from != 4 && from != 6)) return 0;
        const uint32_t pll = kHdmiClocks + (from == 1 ? 0 : 0x1000);
        const uint64_t kHz = (uint64_t(io.read(pll + 0x10) & 0xffff) << 16 | (io.read(pll + 0x14) & 0xffff)) * 19200 >> 16;
        return uint32_t((from == 6 ? kHz / 2 : kHz) * 2 / divide);
    }
    // Whether this screen or the laptop's own panel ran out of pixels since the last call: bit 0, bit 1. Underruns of this socket's INTF and of INTF_5.
    uint32_t ranDry() const {
        const uint32_t was = io.read(kHdmiMdss + 0x1014) & (s->dryBit | 1u << 22);
        if (was) io.write(kHdmiMdss + 0x1018, was);
        return uint32_t((was & s->dryBit) != 0) | (was >> 22 & 1) << 1;
    }

    // The sound that the audio processor hands to this controller, beside the picture: two channels at 48 kHz (dp_audio.c). False without a link.
    bool sound(bool on) const {
        if (!state.linked || !state.showing) return false;
        if (on) {
            // Which packets go out: time stamps, samples, copy management, ISRC, and what kind of sound it is.
            set(main + 0x228, 0, 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6 | 1u << 20);
            set(main + 0x22c, 3, 0);
            const struct { uint16_t at; uint8_t head[4]; } packets[] = {
                {0x240, {0, 2, 0, 1}}, {0x230, {0, 1, 0x17, 0x44}}, {0x2a8, {0, 0x84, 0x1b, 0x44}}, {0x278, {0, 5, 0x0f, 0}},
                {0x290, {0, 6, 0x0f, uint8_t(io.read(main + 0x294) >> 16)}}};
            for (const auto &p : packets) {
                io.write(main + p.at, dpPair(p.head[0], p.head[1]));
                io.write(main + p.at + 4, dpPair(p.head[2], p.head[3]));
            }
            const uint32_t speed = state.rate <= 162000 ? 0 : state.rate <= 270000 ? 1 : state.rate <= 540000 ? 2 : 3;
            io.write(main + 0x210, speed << 4 | 1u << 31 | 1u << 8 | 1u << 14);
        }
        set(main + 0x200, 1, on);
        return true;
    }

    // False when the screen has lost the link.
    bool alive() {
        uint8_t now[6] = {};
        return state.linked && transfer(false, true, 0x202, now, 6) && sheng_dp_check_eq(now, state.lanes);
    }

    // The way of a picture: DMA pipes 4 and 5 > mixers 4 and 5 > INTF_6, or INTF_4 for the USB-C port.
    HdmiStep show(const ShengDpTiming &mode, uint32_t address, uint32_t stride, bool black) {
        if (!state.linked || !sheng_dp_dpu_plan_mode(&mode, &state.plan)) return kHdmiBadMode;
        const HdmiStep step = stream(mode);
        if (step) return step;
        const ShengDpDpuPlan &p = state.plan;
        const uint32_t m = kHdmiMdss, both = p.dual_lm ? 0x22 : 2;
        io.write(out, 0);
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

        const struct { uint16_t at; uint32_t value; } timing[] = {
            {0x25c, 0x000f0004}, {0x08, p.hsync_ctl}, {0x0c, p.vsync_per_f0}, {0x14, p.vsync_pw_f0}, {0x3c, p.disp_hctl}, {0x1c, p.disp_vstart_f0},
            {0x24, p.disp_vend_f0}, {0x40, p.disp_hctl}, {0x2c, p.act_vstart_f0}, {0x34, p.act_vend_f0}, {0x44, 0}, {0x48, 0}, {0x4c, 0},
            {0x50, p.pol_ctl}, {0xa8, 3}, {0x04, 3u << 29}, {0x90, 0x2100}, {0x60, 0x11}, {0x64, p.disp_hctl}, {0x68, 0}};
        for (const auto &v : timing) io.write(out + v.at, v.value);

        io.write(kControl + 0x14, 0xf0000000);
        for (uint32_t at : Few{0xe8u, 0xecu, 0xf0u, 0x50u, 0x80u, 0xb0u, 0x54u, 0x84u, 0xb4u}) io.write(kControl + at, 0);
        io.write(kControl + 0xe4, p.merge_3d_active);
        io.write(kControl + 0xf4, s->outBit);
        io.write(kControl + 0x134, s->outBit);
        io.write(kControl + 0xfc, p.fetch_pipe_active);
        io.write(kControl + 0x10, 1u << 24);
        io.write(kControl + 0xc8, both);
        io.write(kControl + 0x24, p.dual_lm ? 1u << 24 : 0);
        io.write(kControl + 0xcc, p.dual_lm ? both : 0);
        io.write(kControl + 0x100, 1u << 2);
        io.write(kControl + 0x110, s->outBit);
        io.write(kControl + 0x128, s->outBit);
        io.write(kControl + 0x18, p.ctl_flush_start | SHENG_DPU_FLUSH_MERGE3D | SHENG_DPU_FLUSH_LM5 | SHENG_DPU_FLUSH_DMA5);
        io.write(kControl + 0x1c, 1);
        io.write(out, 1);
        state.showing = true;
        state.mode = mode;
        io.sleep(2);
        io.write(main + 4, 0);
        io.delay(200);
        io.write(main + 4, 1u << 7);
        const bool sent = wait(main + 0x40, 1, 1, 100);
        state.ready = io.read(main + 0x40);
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
            io.write(main + 4, 1u << 8);
            io.sleep(2);
            io.write(out, 0);
            io.sleep(20);
            io.write(m + SHENG_DPU_MERGE3D2 + 4, 0);
            io.write(m + SHENG_DPU_LM5, 0);
            for (uint32_t at : Few{0x10u, 0x24u, 0xc8u, 0xccu, 0xfcu, 0xe4u, 0xf4u, 0x134u}) io.write(kControl + at, 0);
            io.write(kControl + 0x100, 1u << 2);
            io.write(kControl + 0x110, s->outBit);
            io.write(kControl + 0x18, SHENG_DPU_FLUSH_DMA4 | SHENG_DPU_FLUSH_DMA5 | SHENG_DPU_FLUSH_LM4 | SHENG_DPU_FLUSH_LM5 | SHENG_DPU_FLUSH_MERGE3D |
                                      SHENG_DPU_FLUSH_INTF | SHENG_DPU_FLUSH_CTL);
            io.write(out + 0x25c, 0x000f000f);
            state.showing = false;
        }
        if (state.pixelClock) {
            io.write(streams + 0x10, 0);
            clockOff(kHdmiClocks + s->pixel);
            (void)source(kHdmiClocks + s->pixelSource, 0);
            state.pixelClock = false;
        }
        if (state.linkClock) {
            io.write(main + 4, 1u << 8);
            io.sleep(2);
            set(main, 1, 0);
            io.write(main + 4, 0);
            clockOff(kHdmiClocks + s->linkPort);
            clockOff(kHdmiClocks + s->link);
            (void)source(kHdmiClocks + s->linkSource, 0);
            state.linkClock = false;
        }
        if (state.on) {
            io.write(lane + 0x10, 0);
            io.delay(100);
            io.write(lane + 0x18, 0x67);
        }
        state.linked = false;
    }
    void stop() {
        linkOff();
        if (!state.on) return;
        clockOff(kHdmiClocks + s->wires);
        io.write(lane + 0x18, 2);
        set(s->phy + 0x08, 1, 0);
        state.on = false;
    }
};

// The timings that screens name by number only (CTA-861). A 4K television lists its 60 pictures a second this way and in no other.
struct CtaMode { uint8_t code; ShengDpTiming mode; };
inline constexpr CtaMode kCtaModes[] = {
    {4, {74250, 1280, 370, 110, 40, 720, 30, 5, 5, 60, 0, 0, 0}},          {16, {148500, 1920, 280, 88, 44, 1080, 45, 4, 5, 60, 0, 0, 0}},
    {19, {74250, 1280, 700, 440, 40, 720, 30, 5, 5, 50, 0, 0, 0}},         {31, {148500, 1920, 720, 528, 44, 1080, 45, 4, 5, 50, 0, 0, 0}},
    {63, {297000, 1920, 280, 88, 44, 1080, 45, 4, 5, 120, 0, 0, 0}},       {64, {297000, 1920, 720, 528, 44, 1080, 45, 4, 5, 100, 0, 0, 0}},
    {95, {297000, 3840, 560, 176, 88, 2160, 90, 8, 10, 30, 0, 0, 0}},      {94, {297000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, 25, 0, 0, 0}},
    {97, {594000, 3840, 560, 176, 88, 2160, 90, 8, 10, 60, 0, 0, 0}},      {96, {594000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, 50, 0, 0, 0}}};

// What limits the pixel clock on the way to the screen, in kHz.
struct HdmiLimits {
    uint32_t link, chip, screen, display;       // the lanes, the HDMI chip (0: it does not say), the screen's socket, the display controller's own clock (0: not known)
    bool operator()(const ShengDpTiming &m) const {
        // Each half of a picture has a pipe of its own, which makes one pixel with each tick, blanking between lines left out; 5% to spare
        // (dpu_core_perf.c, clk_inefficiency_factor). Up to kUsual nothing is asked of it.
        const uint64_t needs = uint64_t(m.h_active / 2) * (uint32_t(m.v_active) + m.v_blank) * m.refresh_hz / 1000 * 105 / 100;
        return m.h_active >= 640 && m.h_active <= 3840 && !(m.h_active & 1) && m.v_active >= 480 && m.v_active <= 2160 && m.pixel_clock_khz <= kMost &&
               m.pixel_clock_khz <= link &&
               (m.pixel_clock_khz <= kUsual || ((!chip || m.pixel_clock_khz <= chip) && m.pixel_clock_khz <= screen && needs <= display));
    }
    static constexpr uint32_t kUsual = 300000, kMost = 600000;      // what has been shown on the A14, and HDMI 2.0's most
};
// chip: the four bytes at 0x80 of the HDMI chip.
inline HdmiLimits hdmiLimits(const HdmiState &s, const uint8_t *chip, uint32_t displayKHz)
{
    HdmiLimits l = {sheng_dp_max_pclk_for_link(s.caps.max_link_rate_khz, s.caps.max_lanes >= 4 ? 4 : 2),
                    s.dpcd[5] & 0x10 && (chip[0] & 7) == 3 ? chip[1] * 2500u : 0, HdmiLimits::kUsual, displayKHz};
    // The screen's own words: HDMI's block has its most up to 340 MHz, HDMI Forum's the most above. Without either it
    // gets what it always did.
    for (uint32_t at = 128; at + 128 <= s.edidBytes; at += 128) {
        const uint8_t *x = s.edid + at;
        if (x[0] != 2 || x[2] < 4 || x[2] > 127) continue;
        for (uint32_t i = 4; i < x[2];) {
            const uint32_t tag = x[i] >> 5, n = x[i] & 31;
            const uint8_t *d = x + i + 1;
            i += 1 + n;
            if (i > x[2] || tag != 3 || n < 5) continue;
            const uint32_t who = d[0] | d[1] << 8 | d[2] << 16;
            const uint32_t most = who == 0x000c03 ? (n >= 7 ? d[6] * 5000u : 0) : who == 0xc45dd8 && n >= 7 ? d[4] * 5000u : 0;
            if (most > l.screen) l.screen = most;
        }
    }
    return l;
}
// The modes named by number, added to those that the screen describes.
inline void hdmiNumbered(HdmiState &s)
{
    ShengDpEdidInfo &info = s.info;
    for (uint32_t at = 128; at + 128 <= s.edidBytes; at += 128) {
        const uint8_t *x = s.edid + at;
        if (x[0] != 2 || x[2] < 4 || x[2] > 127) continue;
        for (uint32_t i = 4; i < x[2];) {
            const uint32_t tag = x[i] >> 5, n = x[i] & 31, from = i + 1;
            i += 1 + n;
            if (i > x[2] || tag != 2) continue;
            for (uint32_t k = from; k < i; ++k) {
                const uint8_t code = x[k] > 128 && x[k] < 193 ? x[k] & 127 : x[k];
                for (const CtaMode &c : kCtaModes) {
                    bool there = c.code != code;
                    for (unsigned j = 0; j < info.mode_count; ++j) {
                        const ShengDpTiming &m = info.modes[j];
                        there = there || (m.h_active == c.mode.h_active && m.v_active == c.mode.v_active && m.refresh_hz == c.mode.refresh_hz);
                    }
                    if (!there && info.mode_count < SHENG_DP_MAX_MODES) info.modes[info.mode_count++] = c.mode;
                }
            }
        }
    }
}

// What the screen can show of all that. First comes the size that it asks for, with a clock that has been shown to work: faster ones are
// there to be chosen in System Settings. A 4K screen starts with the largest size with at least 50 pictures a second, before 4K with 30.
// `no`: a mode that did not work here.
template<class No>
unsigned hdmiModes(const ShengDpEdidInfo &info, const HdmiLimits &fits, ShengDpTiming *to, unsigned &best, No no)
{
    unsigned count = 0;
    uint64_t most = 0;
    best = 0;
    for (unsigned i = 0; i < info.mode_count; ++i) {
        const ShengDpTiming &m = info.modes[i];
        if (!fits(m) || no(m)) continue;
        const bool usual = m.pixel_clock_khz <= HdmiLimits::kUsual;
        const uint64_t score = (usual ? 1ull << 42 : 0) + (m.refresh_hz >= 50 ? 1ull << 41 : 0) + (m.preferred ? 1ull << 40 : 0) +
                               uint64_t(m.h_active) * m.v_active * 256 + (m.refresh_hz < 256 ? m.refresh_hz : 255);
        if (score > most) {
            most = score;
            best = count;
        }
        to[count++] = m;
    }
    return count;
}

// What to do about a screen on the USB-C port. now: the port's word (A14PortTalk.h, `screen`), round: every 250 ms. In a14-usb-70 to 72 a dock
// answered the first message of nearly every try and then said "not now" for the 2.4 s that a try took, after which this side was switched off
// and began from zero, five times in 45 s. So now this side is ready before the dock says that a screen is there, as in Linux, stays on, and
// asks gently for 20 s. Only then come the restarts, each with more of it: this side, the chip at the plug as well, everything off for 5 s and
// for 20 s. The log says which one the picture came after. A dock that does not say whether a screen is there (a14-usb-68) is asked now and then.
enum PlugStep : int { kPlugNothing, kPlugOn, kPlugAsk, kPlugLinkAgain, kPlugChipAgain, kPlugOff };
struct PlugWatch {
    static constexpr uint32_t kScreen = 0x40, kWays = 0xbf, kRises = 10, kStages = 6;
    static constexpr uint32_t kUntil[kStages] = {30, 40, 50, 65, 80, 0};        // how many times it is asked before the next stage
    uint32_t word = 0, asks = 0, stage = 0, rises = 0, quiet = 0, at = 0;
    bool on = false, seen = false;                          // this side has power; the dock has named a screen since it was plugged in
    PlugStep due(uint32_t now, uint32_t round) {
        if (!now || (word && (now ^ word) & kWays)) {
            const bool was = on;
            *this = {};
            return was ? kPlugOff : kPlugNothing;
        }
        if (now != word) {
            const bool there = now & kScreen;
            if (there && !(word & kScreen) && rises < kRises) {
                ++rises;
                asks = stage = 0;
                at = round;
            } else if (!there) at = round + 20;
            seen |= there;
            if (!word) at = round;
            word = now;
        }
        if (stage == kStages - 1 || int32_t(round - at) < 0) return kPlugNothing;
        if (!on) {
            on = true;
            if (!(word & kScreen)) at = round + 20;
            return kPlugOn;
        }
        if (!(word & kScreen)) {
            if (quiet == 10) return kPlugNothing;
            at = round + (4u << (++quiet < 6 ? quiet : 6));
            return kPlugAsk;
        }
        if (asks < kUntil[stage]) {
            at = round + (++asks < 8 ? 1 : 2);
            return kPlugAsk;
        }
        if (++stage < 3) return stage == 1 ? kPlugLinkAgain : kPlugChipAgain;
        on = false;
        at = round + (stage == 3 ? 20 : 80);
        return kPlugOff;
    }
    // A picture is on, or was. This side stays ready for the next one.
    void good() { asks = stage = quiet = 0; }
    // Whether the dock has to name a screen itself: it did before, so its silence now means something, as with a screen that was switched off.
    bool strict() const { return seen && !(word & kScreen); }
    // The dock says that a screen is there, but not which one.
    bool blind() const { return word & kScreen && (asks == 12 || asks == 36 || asks == 46 || asks == 60 || asks == 75); }
    // Whether the dock's side is told to wake up. It may be this first write that some take badly, so not in each stage.
    bool rouse() const { return !(stage & 1); }
    // For the word that a picture was started with: another plug, the other way up, or a screen that has gone.
    static bool gone(uint32_t with, uint32_t now) { return (with ^ now) & kWays || (with & ~now & kScreen); }
};

// The mode to run for modes[index], which did not work here: one with a usual clock, of the same size if there is one, or else the largest. macOS is
// told nothing of it: a screen that goes and comes back with other modes loses its settings, and the laptop's own screen stutters meanwhile.
// `count` when there is none.
inline unsigned hdmiStandIn(const ShengDpTiming *modes, unsigned count, unsigned index)
{
    unsigned best = count;
    uint64_t most = 0;
    for (unsigned i = 0; i < count; ++i) {
        const ShengDpTiming &m = modes[i];
        if (i == index || m.pixel_clock_khz > HdmiLimits::kUsual) continue;
        const uint64_t score = (m.h_active == modes[index].h_active && m.v_active == modes[index].v_active ? 1ull << 42 : 0) +
                               (m.refresh_hz >= 50 ? 1ull << 41 : 0) + uint64_t(m.h_active) * m.v_active * 256 + (m.refresh_hz < 256 ? m.refresh_hz : 255);
        if (score > most) {
            most = score;
            best = i;
        }
    }
    return best;
}

// Watches a mode with a faster clock than the usual for its first seconds, and says when it has to go. The picture itself cannot be seen from here, so
// it counts what can be: the pictures sent, the times that the lanes or the laptop's own panel ran out of pixels, bits that the HDMI chip got
// wrong, and a screen that goes away. One loss may be the screen changing over, a second one is not.
constexpr bool sameMode(const ShengDpTiming &a, const ShengDpTiming &b) {
    return a.pixel_clock_khz == b.pixel_clock_khz && a.h_active == b.h_active && a.v_active == b.v_active && a.refresh_hz == b.refresh_hz;
}
struct HdmiTrial {
    static constexpr uint32_t kSettleMs = 1000, kLongMs = 12000;
    ShengDpTiming mode;
    uint32_t ms, counted, frames, dry, wrong, lost;     // counted: the ms in which `frames` came
    bool on, fresh;             // fresh: the counters have just started again, so what the next look finds is no measure
    void begin(const ShengDpTiming &m) {
        on = m.pixel_clock_khz > HdmiLimits::kUsual;
        if (!on) return;        // what was lost before stays: after a loss the screen comes back with a usual mode, and macOS chooses again
        *this = {m, 0, 0, 0, 0, 0, sameMode(m, mode) ? lost : 0, true, true};
    }
    // passed: ms since the last call. sent: pictures since then. ranDry: a sign of too few pixels since then. errors: bits.
    bool bad(uint32_t passed, uint32_t sent, bool ranDry, uint32_t errors) {
        if (!on) return false;
        if (fresh) {
            fresh = false;
            return false;
        }
        ms += passed;
        if (ms <= kSettleMs) return false;
        counted += passed;
        frames += sent;
        dry += ranDry;
        wrong += errors;
        const uint32_t due = uint32_t(uint64_t(mode.refresh_hz) * counted / 1000);
        if (dry > 2 || wrong > 5000 || (counted >= 2000 && (frames < due * 9 / 10 || frames > due * 11 / 10 + 2))) return true;
        if (ms >= kLongMs) {
            on = false;
            lost = 0;
        }
        return false;
    }
    bool gone() {
        fresh = true;
        return on && ++lost >= 2;
    }
};

}
