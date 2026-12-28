// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/yoga-usb/A14HidI2c.h against a model of the GENI engine with one HID over I2C device behind it, and of
// A14Touchpad.h with the touchpad's own report descriptor.
#include "A14HidI2c.h"
#include "A14Touchpad.h"
#include <cstdio>
#include <cstdlib>
#include <array>
#include <string>
#include <utility>
#include <vector>
using namespace a14;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

// The Mouse and Touch Pad collections of Microsoft's sample precision touchpad, shortened.
static const uint8_t mouse[] = {0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x02,0x09,0x01,0xa1,0x00,0x05,0x09,0x19,0x01,0x29,0x02,0x25,0x01,
    0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x06,0x81,0x03,0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x02,0x81,0x06,
    0xc0,0xc0};
static const uint8_t pad[] = {0x05,0x0d,0x09,0x05,0xa1,0x01,0x85,0x04,0x09,0x22,0xa1,0x02,0x15,0x00,0x25,0x01,0x09,0x42,0x75,0x01,
    0x95,0x08,0x81,0x02,0xc0,0xc0};

// The report descriptor of the A14's PixArt touchpad (093a:3011): a mouse, and a touchpad with five fingers in report 0x54.
static const uint8_t pixart[] = {
    0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x01,0x05,0x01,0x09,0x01,0xa1,0x00,0x05,0x09,0x19,0x01,0x29,0x02,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x06,
    0x81,0x03,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x03,0x81,0x26,0xc0,0xc0,0x05,0x0d,0x09,0x05,0xa1,0x01,0x85,0x54,0x05,0x09,
    0x09,0x01,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02,0x95,0x02,0x81,0x03,0x06,0x01,0xff,0x09,0x01,0x95,0x01,0x81,0x02,0x05,0x0d,0x09,0x54,0x25,0x05,0x75,
    0x04,0x95,0x01,0x81,0x02,0x09,0x56,0x55,0x0c,0x66,0x01,0x10,0x47,0xff,0xff,0x00,0x00,0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x01,0x81,0x02,0x05,0x0d,0x09,0x22,
    0xa1,0x02,0x09,0x47,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x02,0x81,0x03,0x09,0x51,0x25,0x0a,0x75,0x04,0x95,0x01,0x81,0x02,0x05,0x01,
    0x09,0x30,0x35,0x00,0x46,0xda,0x04,0x26,0x47,0x0f,0x55,0x0e,0x65,0x11,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x31,0x46,0xf4,0x02,0x26,0x4e,0x09,0x81,0x02,0xc0,0x05,
    0x0d,0x09,0x22,0xa1,0x02,0x09,0x47,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x02,0x81,0x03,0x09,0x51,0x25,0x0a,0x75,0x04,0x95,0x01,0x81,
    0x02,0x05,0x01,0x09,0x30,0x35,0x00,0x46,0xda,0x04,0x26,0x47,0x0f,0x55,0x0e,0x65,0x11,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x31,0x46,0xf4,0x02,0x26,0x4e,0x09,0x81,
    0x02,0xc0,0x05,0x0d,0x09,0x22,0xa1,0x02,0x09,0x47,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x02,0x81,0x03,0x09,0x51,0x25,0x0a,0x75,0x04,
    0x95,0x01,0x81,0x02,0x05,0x01,0x09,0x30,0x35,0x00,0x46,0xda,0x04,0x26,0x47,0x0f,0x55,0x0e,0x65,0x11,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x31,0x46,0xf4,0x02,0x26,
    0x4e,0x09,0x81,0x02,0xc0,0x05,0x0d,0x09,0x22,0xa1,0x02,0x09,0x47,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x02,0x81,0x03,0x09,0x51,0x25,
    0x0a,0x75,0x04,0x95,0x01,0x81,0x02,0x05,0x01,0x09,0x30,0x35,0x00,0x46,0xda,0x04,0x26,0x47,0x0f,0x55,0x0e,0x65,0x11,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x31,0x46,
    0xf4,0x02,0x26,0x4e,0x09,0x81,0x02,0xc0,0x05,0x0d,0x09,0x22,0xa1,0x02,0x09,0x47,0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0x81,0x02,0x95,0x02,0x81,0x03,
    0x09,0x51,0x25,0x0a,0x75,0x04,0x95,0x01,0x81,0x02,0x05,0x01,0x09,0x30,0x35,0x00,0x46,0xda,0x04,0x26,0x47,0x0f,0x55,0x0e,0x65,0x11,0x75,0x10,0x95,0x01,0x81,0x02,
    0x09,0x31,0x46,0xf4,0x02,0x26,0x4e,0x09,0x81,0x02,0xc0,0x06,0x01,0xff,0x09,0x02,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x35,0x00,0x47,0xff,0xff,0x00,0x00,0x75,0x10,
    0x95,0x01,0x81,0x02,0x09,0x03,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x04,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x05,0x75,0x10,0x95,0x01,0x81,0x02,0x09,0x06,0x75,0x10,
    0x95,0x01,0x81,0x02,0x09,0x1f,0x75,0x20,0x95,0x01,0x81,0x02,0x05,0x0d,0x85,0x02,0x09,0x55,0x15,0x00,0x25,0x05,0x75,0x08,0x95,0x01,0xb1,0x02,0x05,0x0d,0x85,0x06,
    0x09,0x59,0x15,0x00,0x25,0x0f,0x75,0x08,0x95,0x01,0xb1,0x02,0x05,0x0d,0x85,0x07,0x09,0x60,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0xb1,0x02,0x95,0x0f,0xb1,0x03,
    0x06,0x00,0xff,0x85,0x0b,0x09,0xc5,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x96,0x00,0x01,0xb1,0x02,0x06,0x00,0xff,0x85,0x0d,0x09,0x06,0x15,0x00,0x27,0xff,0xff,0x00,
    0x00,0x75,0x20,0x95,0x01,0xb1,0x02,0xc0,0x05,0x0d,0x09,0x0e,0xa1,0x01,0x05,0x0d,0x09,0x22,0xa1,0x02,0x85,0x03,0x09,0x52,0x15,0x00,0x25,0x0a,0x75,0x08,0x95,0x01,
    0xb1,0x02,0xc0,0x05,0x0d,0x09,0x22,0xa1,0x00,0x85,0x05,0x09,0x57,0x09,0x58,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x02,0xb1,0x02,0x95,0x06,0xb1,0x03,0xc0,0xc0,0x06,
    0x00,0xff,0x09,0x01,0xa1,0x01,0x85,0x42,0x09,0x06,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x03,0xb1,0x02,0x85,0x43,0x09,0x06,0x15,0x00,0x26,0xff,0x00,0x75,0x08,
    0x95,0x03,0xb1,0x02,0x06,0x00,0xff,0x85,0x41,0x09,0x05,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x96,0x00,0x01,0xb1,0x02,0xc0,
};

struct Model {
    uint32_t reg[0x1000 / 4] = {}, status = 0;
    bool present = true, mute = false, active = false, hold = false, reading = false;
    std::vector<uint8_t> tx, reply, report;
    std::vector<uint32_t> fifo;
    size_t replyAt = 0, rxLeft = 0;
    unsigned resets = 0, powers = 0, sleeps = 0;
    unsigned greetings = 0;
    std::vector<uint8_t> light;    // the last long report 0x5a, as it is read back
    uint8_t mode = 0;
    uint8_t descriptor[30] = {30,0, 0,1, 0,0, 0x21,0, 0x24,0, 18,0, 0,0, 0,0, 5,0, 6,0, 0xf3,4, 0x15,0x33, 1,0, 0,0,0,0};
    Model() {
        reg[GeniFwRevision / 4] = 3u << 8; reg[GeniHwParam0 / 4] = reg[GeniHwParam1 / 4] = 16u << 16;
        report.assign(mouse, mouse + sizeof mouse); report.insert(report.end(), pad, pad + sizeof pad);
        while (report.size() < 300) report.push_back(0xc0);
        descriptor[4] = uint8_t(report.size()); descriptor[5] = uint8_t(report.size() >> 8);
    }
    void finishWrite() {
        active = false; status |= IrqDone;
        if (tx.size() == 2 && tx[0] == 1) reply.assign(descriptor, descriptor + 30);
        else if (tx.size() == 2 && tx[0] == 0x21) reply = report;
        else if (tx.size() == 4 && tx[0] == 5 && tx[3] == 1) { ++resets; reply.assign(18, 0); }
        else if (tx.size() == 4 && tx[0] == 5 && tx[3] == 8) ++powers;
        else if (tx.size() == 10 && tx[0] == 5 && !tx[1] && tx[2] == 0x33 && tx[3] == 3 && tx[4] == 6 && !tx[5]) {
            CHECK(tx[6] == 4 && !tx[7] && tx[8] == 3);
            mode = tx[9];
        } else if (tx.size() == 25 && tx[0] == 5 && !tx[1] && tx[2] == 0x3f && tx[3] == 3 && tx[4] == 0x5a && tx[5] == 6 && !tx[6]) {
            // The length counts itself and the ID.
            CHECK(tx[7] == 18 && !tx[8] && tx[9] == 0x5a && tx[10] == 'A' && tx[24] == 0x0f);
            ++greetings;
        } else if (tx.size() == 73 && tx[2] == 0x3f && tx[3] == 3 && tx[4] == 0x5a && tx[5] == 6 && !tx[6]) {
            CHECK(tx[7] == 66 && !tx[8] && tx[9] == 0x5a);
            light.assign(tx.begin() + 7, tx.end());
        } else if (tx.size() == 7 && tx[0] == 5 && !tx[1] && tx[2] == 0x3f && tx[3] == 2 && tx[4] == 0x5a && tx[5] == 6 && !tx[6]) reply = light;
        else if (tx.size() == 6 && tx[0] == 5 && tx[2] == 0x33 && tx[3] == 2 && tx[4] == 6) reply = {4, 0, 3, mode};
        else CHECK(!"known command");
        replyAt = 0;
    }
    void refill() {
        while (reading && active && fifo.size() < 16 && rxLeft) {
            uint32_t w = 0;
            for (unsigned k = 0; k < 4 && rxLeft; ++k, --rxLeft) w |= uint32_t(replyAt < reply.size() ? reply[replyAt++] : 0xff) << (8 * k);
            fifo.push_back(w);
        }
        if (reading && active && !rxLeft) { active = false; status |= IrqDone; }
    }
    uint32_t read(uint32_t r) {
        if (r == GeniIrqStatus) {
            refill();
            if (active && !reading && !mute && reg[GeniTxWatermark / 4]) status |= IrqTxWatermark;   // the FIFO ran low
            return status;
        }
        if (r == GeniTxFifoStatus) return 0;
        if (r == GeniRxFifoStatus) return uint32_t(fifo.size());
        if (r == GeniRxFifo) { CHECK(!fifo.empty()); const uint32_t w = fifo.front(); fifo.erase(fifo.begin()); return w; }
        return reg[r / 4];
    }
    void write(uint32_t r, uint32_t v) {
        reg[r / 4] = v;
        if (r == GeniIrqClear) status &= ~v;
        if (r == GeniCmdCtrl) { active = false; status |= v == 4 ? IrqCancel : IrqAbort; }
        if (r == GeniCmd0) {
            CHECK(!active && (v >> 9 & 0x7f) == 0x15);
            reading = v >> 27 == 2; hold = v >> 2 & 1; active = true;
            if (mute) return;
            if (!present) { active = false; status |= 1u << 10 | IrqDone; return; }
            if (reading) rxLeft = reg[GeniRxLen / 4]; else tx.clear();
        }
        if (r == GeniTxWatermark && v && active && !mute) status |= IrqTxWatermark;
        if (r == GeniTxFifo) {
            CHECK(active && !reading);
            for (unsigned k = 0; k < 4 && tx.size() < reg[GeniTxLen / 4]; ++k) tx.push_back(uint8_t(v >> (8 * k)));
            if (tx.size() == reg[GeniTxLen / 4]) finishWrite();
        }
    }
    void delay(unsigned) {}
    void sleep(unsigned) { ++sleeps; }
};

struct Contact { uint8_t id, bits; uint16_t x, y; };   // bits: confidence 1, tip 2

// A report as the pad sends it: ID, count and button, scan time, five contacts, 14 bytes of its own.
static std::vector<uint8_t> padReport(std::vector<Contact> contacts, bool button, uint16_t scan) {
    std::vector<uint8_t> r = {0x54, uint8_t(contacts.size() << 4 | button), uint8_t(scan), uint8_t(scan >> 8)};
    contacts.resize(5);
    for (const Contact &c : contacts)
        for (uint8_t b : {uint8_t(c.id << 4 | c.bits), uint8_t(c.x), uint8_t(c.x >> 8), uint8_t(c.y), uint8_t(c.y >> 8)}) r.push_back(b);
    r.resize(43);
    return r;
}

struct Seen { int x, y, type, state, size, pressure, id; };
struct Sent { bool button; uint32_t ms; std::vector<Seen> fingers; };
static Sent decode(const uint8_t *b, uint32_t n) {   // as Linux hid-magicmouse.c reads a Magic Trackpad 2
    CHECK(n >= 4 && (n - 4) % 9 == 0 && b[0] == 0x31 && (b[1] & 6) == 4);
    Sent s = {bool(b[1] & 1), uint32_t(b[1] >> 3 | b[2] << 5 | b[3] << 13), {}};
    for (const uint8_t *f = b + 4; f < b + n; f += 9)
        s.fingers.push_back({int32_t(uint32_t(f[1]) << 27 | uint32_t(f[0]) << 19) >> 19,
                             int32_t(uint32_t(f[3]) << 30 | uint32_t(f[2]) << 22 | uint32_t(f[1]) << 14) >> 19,
                             f[3] >> 2 & 7, f[3] >> 5, f[6], f[7], f[8] & 0xf});
    return s;
}

// Hands of 1 to 5 fingers in 0.1 mm, y from the top; what is expected is the thumb's place, or -1.
static void thumbs() {
    struct Hand { const char *what; int thumb; std::vector<std::pair<int, int>> at; };
    const Hand hands[] = {
        {"one finger", -1, {{600, 700}}},
        {"two fingers side by side", -1, {{500, 350}, {700, 330}}},
        {"two fingers at a slant", -1, {{500, 450}, {650, 300}}},
        {"a thumb resting below one finger", 0, {{550, 710}, {400, 300}}},
        {"a thumb resting below two fingers", 1, {{500, 450}, {450, 710}, {700, 430}}},
        {"three fingers", -1, {{500, 360}, {700, 330}, {900, 380}}},
        {"thumb and three fingers spread", 0, {{420, 630}, {500, 270}, {690, 220}, {870, 270}}},
        {"thumb and three fingers together", 3, {{580, 390}, {650, 370}, {730, 390}, {560, 500}}},
        {"the same with the left hand", 0, {{740, 500}, {580, 390}, {650, 370}, {730, 390}}},
        {"thumb and four fingers spread", 0, {{360, 630}, {440, 300}, {600, 220}, {760, 230}, {930, 300}}},
        {"thumb and four fingers together", 0, {{530, 500}, {550, 390}, {610, 360}, {690, 370}, {770, 410}}},
        {"four fingers of a flat hand", -1, {{450, 380}, {630, 330}, {810, 330}, {990, 430}}},
        {"four fingers, the little one far down", -1, {{450, 380}, {630, 330}, {810, 330}, {980, 510}}},
        {"four fingers at a slant", -1, {{400, 260}, {570, 330}, {730, 430}, {880, 570}}},
        {"four fingers in one column", -1, {{500, 200}, {500, 300}, {500, 400}, {500, 480}}},
    };
    for (const Hand &h : hands) {
        TouchFrame::Touch t[5] = {};
        for (size_t i = 0; i < h.at.size(); ++i) { t[i].id = uint8_t(i); t[i].x = h.at[i].first * 10; t[i].y = h.at[i].second * 10; }
        const int got = thumbOf(t, uint32_t(h.at.size()));
        if (got != h.thumb) printf("%s: %d\n", h.what, got);
        CHECK(got == h.thumb);
    }

    // In the frames: the thumb's type is 1, it stays when the hand comes together, and a finger that lands much later does not take it away.
    TrackpadFrames frames(12420, 7560);
    std::vector<Sent> sent;
    uint64_t us = 1000000;
    uint16_t scan = 0;
    const auto step = [&](std::vector<std::array<int, 3>> at) {
        TouchFrame f;
        f.count = uint32_t(at.size());
        for (size_t i = 0; i < at.size(); ++i) { f.touch[i].id = uint8_t(at[i][0]); f.touch[i].x = at[i][1]; f.touch[i].y = at[i][2]; }
        f.scan = scan = uint16_t(scan + 80);
        frames.push(f, us += 8000, [&](const uint8_t *p, uint32_t n) { sent.push_back(decode(p, n)); });
    };
    const auto types = [&] { std::string s; for (const Seen &f : sent.back().fingers) s += char('0' + f.type); return s; };
    step({{0, 5000, 2700}}); CHECK(types() == "2");
    step({{0, 5000, 2700}, {1, 4200, 6300}}); CHECK(types() == "21");
    step({{0, 5000, 2700}, {1, 4200, 6300}, {2, 6900, 2200}, {3, 8700, 2700}}); CHECK(types() == "2145");
    for (int i = 0; i < 20; ++i) step({{0, 5000, 2700}, {1, 4200, 6300}, {2, 6900, 2200}, {3, 8700, 2700}});
    step({{0, 5800, 3900}, {1, 5600, 4000}, {2, 6500, 3700}, {3, 7300, 3900}}); CHECK(types() == "2145");
    step({}); step({{4, 4200, 7000}}); CHECK(types() == "2");   // a new touch starts anew
}

static void touchpad() {
    TouchpadLayout l;
    CHECK(parseTouchpad(pixart, sizeof pixart, l) && l.touches() && l.mouse());
    CHECK(l.touchId == 0x54 && l.slots == 5 && l.maxX == 3911 && l.maxY == 2382 && l.width == 12420 && l.height == 7560);
    CHECK(l.modeId == 3 && l.switchId == 5 && l.switchValue == 3 && l.mouseId == 1 && l.wheel.bits == 8);
    for (uint32_t cut = 0; cut < sizeof pixart; ++cut) { TouchpadLayout part; (void)parseTouchpad(pixart, cut, part); }
    TouchpadLayout sample;   // no touch mode in the shortened sample
    std::vector<uint8_t> both(mouse, mouse + sizeof mouse); both.insert(both.end(), pad, pad + sizeof pad);
    CHECK(parseTouchpad(both.data(), uint32_t(both.size()), sample) && sample.mouse() && sample.mouseId == 2 && !sample.touches());

    TouchFrame f;
    auto r = padReport({{0, 3, 3911, 2382}, {1, 2, 5, 5}, {2, 1, 9, 9}}, true, 0x1234);   // a finger, a palm, one just lifted
    CHECK(readTouches(l, r.data(), uint32_t(r.size()), f) && f.count == 1 && f.button && f.scan == 0x1234 && f.palms == 2);
    CHECK(f.touch[0].id == 0 && f.touch[0].x == 12420 && f.touch[0].y == 7560);
    CHECK(readTouches(l, r.data(), 9, f) && !readTouches(l, r.data(), 1, f));
    r[0] = 1; CHECK(!readTouches(l, r.data(), uint32_t(r.size()), f));

    // What macOS gets as a trackpad.
    TrackpadFrames frames(l.width, l.height);
    std::vector<Sent> sent;
    uint64_t us = 5000000;
    uint16_t scan = 65000;
    const auto push = [&](std::vector<Contact> contacts, bool button = false, unsigned step = 80) {
        us += step * 100 + (us / 100 % 3) * 200;   // the bus adds jitter that the pad's clock does not have
        scan = uint16_t(scan + step);
        const auto b = padReport(contacts, button, scan);
        CHECK(readTouches(l, b.data(), uint32_t(b.size()), f));
        sent.clear();
        frames.push(f, us, [&](const uint8_t *p, uint32_t n) { CHECK(n <= TrackpadFrames::kReport); sent.push_back(decode(p, n)); });
    };
    push({});
    CHECK(sent.empty());
    push({{7, 3, 0, 0}});
    CHECK(sent.size() == 1 && sent[0].fingers.size() == 1 && sent[0].fingers[0].state == 3 && sent[0].fingers[0].id == 1);
    CHECK(sent[0].fingers[0].x == -3678 && sent[0].fingers[0].y == 2478 && sent[0].fingers[0].type == 2 && !sent[0].button);
    uint32_t ms = sent[0].ms;
    for (unsigned i = 0; i < 20; ++i) {   // across the wrap of the pad's clock
        push({{7, 3, uint16_t(200 * i), 2382}});
        CHECK(sent.size() == 1 && sent[0].ms == ms + 8 && sent[0].fingers[0].state == 4 && sent[0].fingers[0].size && sent[0].fingers[0].pressure);
        ms += 8;
    }
    CHECK(sent[0].fingers[0].y == -2587);
    push({{7, 3, 3911, 1191}, {9, 3, 100, 100}}, true);   // a second finger, and the click
    CHECK(sent.size() == 1 && sent[0].button && sent[0].fingers.size() == 2 && sent[0].fingers[0].x == 3934 && sent[0].fingers[0].state == 4);
    CHECK(sent[0].fingers[1].id == 2 && sent[0].fingers[1].state == 3 && sent[0].fingers[1].type == 3);
    push({{7, 3, 3911, 1191}, {9, 3, 100, 100}}, true, 40);
    CHECK(sent.empty() && frames.skipped == 1);           // reports that come faster than a trackpad's
    push({{9, 3, 100, 100}}, false, 40);                   // the first finger leaves
    CHECK(sent.size() == 1 && !sent[0].button && sent[0].fingers.size() == 2 && sent[0].fingers[0].state == 7 && !sent[0].fingers[0].size);
    push({{9, 3, 100, 100}, {7, 3, 50, 50}});             // and comes back in its old place
    CHECK(sent[0].fingers.size() == 2 && sent[0].fingers[0].id == 1 && sent[0].fingers[0].state == 3 && sent[0].fingers[1].state == 4);
    push({{9, 3, 100, 100}});
    ms = sent[0].ms;
    push({});
    CHECK(sent.size() == 4 && sent[0].fingers[0].state == 7 && sent[1].ms == sent[0].ms + 10 && sent[2].fingers[0].state == 0);
    CHECK(!sent[2].fingers[0].type && sent[3].fingers.empty() && sent[3].ms == sent[0].ms + 20 && sent[0].ms > ms);
    ms = sent[3].ms;
    push({}); CHECK(sent.empty());
    push({{3, 3, 9, 9}}); CHECK(sent.size() == 1 && sent[0].ms > ms && sent[0].fingers[0].id == 1);
    uint8_t reply[24];
    CHECK(TrackpadFrames::feature(0xd9, l.width, l.height, false, reply) == 17 && reply[1] == 0x84 && reply[2] == 0x30);
    const uint8_t corners[8] = {0x44, 0xe3, 0x52, 0xff, 0xbc, 0x1e, 0xe4, 0x26};
    CHECK(!memcmp(reply + 9, corners, 8) && !TrackpadFrames::feature(0xdb, 1, 1, false, reply));
    CHECK(TrackpadFrames::feature(2, 1, 1, true, reply) == 2 && reply[1] == 1);

    // What it gets as a mouse: 10 mm at 400 counts per inch, in one direction and back.
    TouchMouse m;
    int x = 0, y = 0, w = 0, reports = 0, buttons = 0;
    us = 0;
    const auto drain = [&] {
        uint8_t b[TouchMouse::kReport];
        if (!m.report(us, b)) return;
        ++reports;
        x += int16_t(b[2] | b[3] << 8); y += int16_t(b[4] | b[5] << 8); w += int8_t(b[6]); buttons = b[1];
    };
    const auto feed = [&](std::vector<Contact> contacts, bool button = false) {
        const auto b = padReport(contacts, button, 0);
        CHECK(readTouches(l, b.data(), uint32_t(b.size()), f));
        m.touches(f);
        for (unsigned i = 0; i < 8; ++i, us += 1000) drain();
    };
    for (unsigned i = 0; i <= 100; ++i) feed({{0, 3, uint16_t(1000 + 315 * i / 100), 1000}});   // 315 units are 10 mm
    CHECK(x >= 155 && x <= 158 && !y && !w && reports <= 101);
    for (unsigned i = 0; i <= 100; ++i) feed({{0, 3, 1315, uint16_t(1000 - 315 * i / 100)}});
    CHECK(y <= -155 && y >= -158);
    x = y = 0;
    feed({{1, 3, 3000, 200}}); CHECK(!x && !y);           // another finger is not a jump
    for (unsigned i = 0; i <= 100; ++i) feed({{1, 3, 3000, uint16_t(2000 - 8 * i)}, {2, 3, 2000, uint16_t(2000 - 8 * i)}});
    CHECK(!x && !y && w >= 9 && w <= 10);                   // 25 mm upwards
    feed({{1, 3, 3000, 1200}, {2, 3, 2000, 1200}}, true); CHECK(buttons == 2);
    feed({{1, 3, 3000, 1200}}, true); CHECK(buttons == 2);
    feed({{1, 3, 3000, 1200}}); CHECK(buttons == 0);
    feed({{1, 3, 3000, 1200}}, true); CHECK(buttons == 1);
    for (unsigned i = 0; i <= 10; ++i) feed({{1, 3, 3000, 1200}, {2, 3, uint16_t(100 + 31 * i), 100}}, true);
    CHECK(buttons == 1 && x > 100);                          // one finger holds, another drags
    feed({}); CHECK(buttons == 0);
    // A thumb that presses while a finger points is the left button, two fingers beside each other are the right one.
    feed({{1, 3, 2000, 700}, {2, 3, 1800, 1900}}, true); CHECK(buttons == 1);
    feed({}); CHECK(buttons == 0);
    feed({{1, 3, 2000, 700}, {2, 3, 2500, 900}}, true); CHECK(buttons == 2);
    feed({});
    feed({{1, 3, 2000, 700}, {2, 3, 2500, 900}, {3, 3, 1800, 1900}}, true); CHECK(buttons == 2);
    feed({});
    // The other choices of Settings.
    feed({{1, 3, 3700, 2200}}, true); CHECK(buttons == 1);
    feed({});
    m.rule.width = int32_t(l.width); m.rule.height = int32_t(l.height);
    m.rule.two = false; m.rule.corner = ClickRule::RightCorner;
    feed({{1, 3, 3700, 2200}}, true); CHECK(buttons == 2);
    feed({});
    feed({{1, 3, 200, 2200}}, true); CHECK(buttons == 1);
    feed({});
    feed({{1, 3, 3700, 900}}, true); CHECK(buttons == 1);
    feed({});
    feed({{1, 3, 2000, 700}, {2, 3, 2500, 900}}, true); CHECK(buttons == 1);
    feed({});
    m.rule.corner = ClickRule::LeftCorner;
    feed({{1, 3, 200, 2200}}, true); CHECK(buttons == 2);
    feed({});
    m.rule = ClickRule();
    m.reset(); x = y = w = 0;
    const uint8_t plain[] = {1, 2, 0xfe, 3, 0xff};         // the pad's own mouse mode
    m.motion(l, plain, sizeof plain); us += 8000; drain();
    CHECK(x == -2 && y == 3 && w == -1 && buttons == 2);

    // Whether the pointer follows.
    PointerCheck check;
    uint32_t pictures = 0;
    const auto stroke = [&](unsigned perReport) {
        for (unsigned i = 0; i <= 50; ++i, us += 8000, pictures += perReport) {
            const auto b = padReport({{0, 3, uint16_t(500 + 40 * i), 700}}, false, 0);
            CHECK(readTouches(l, b.data(), uint32_t(b.size()), f)); check.push(f, pictures, us);
        }
        const auto b = padReport({}, false, 0);
        CHECK(readTouches(l, b.data(), uint32_t(b.size()), f)); check.push(f, pictures, us);
    };
    stroke(0); stroke(0); CHECK(check.still == 2 && !check.ignored());
    stroke(0); CHECK(check.ignored());
    check.reset(); stroke(1); for (unsigned i = 0; i < 9; ++i) stroke(0);
    CHECK(check.moved == 1 && check.still == 9 && !check.ignored());
}

// What the trackpad sees while the mouse has the button, a frame every 8 ms. A tap is a touch shorter than half a second.
static void presses() {
    HeldTouches held(12420, 7560);
    TrackpadFrames frames(12420, 7560);
    uint64_t us = 9000000, made = 0;
    unsigned taps = 0, touches = 0, buttons = 0;
    int down = 0;
    bool button = false;
    Seen seen[6] = {};
    const auto send = [&](const uint8_t *p, uint32_t n) {
        const Sent s = decode(p, n);
        buttons += s.button && !button;
        button = s.button;
        for (const Seen &f : s.fingers) {
            const bool on = f.state == 3 || f.state == 4;
            if (on && !seen[f.id].state && !down++) { made = us; ++touches; }
            if (!on && seen[f.id].state && !--down) taps += us - made < HeldTouches::kTapUs;
            if (on) seen[f.id] = f;
            else seen[f.id].state = 0;
        }
    };
    const auto step = [&](std::vector<TouchFrame::Touch> at, bool pressed, unsigned times = 1, uint16_t palms = 0) {
        for (; times; --times, us += 8000) {
            TouchFrame f, idle;
            for (const TouchFrame::Touch &t : at) f.touch[f.count++] = t;
            f.button = pressed;
            f.palms = palms;
            f.scan = uint16_t(us / 100);
            frames.push(held.follow(f, us), us, send);
            for (unsigned ms = 1; ms < 8; ++ms) if (held.waiting(us + ms * 1000, idle)) frames.push(idle, us + ms * 1000, send);
        }
    };
    const auto rest = [&](unsigned ms) {   // the pad is silent
        TouchFrame idle;
        for (; ms; --ms, us += 1000) if (held.waiting(us, idle)) frames.push(idle, us, send);
    };
    step({{0, 3000, 3000}}, false, 10); step({}, false);
    CHECK(taps == 1 && touches == 1 && !down);                                // a tap stays one, and ends at once
    step({{0, 4000, 3000}}, false, 4);
    const Seen before = seen[1];
    step({{0, 4000, 3000}}, true, 3); step({{0, 4700, 2500}}, true, 6);
    CHECK(button && seen[1].x == before.x && seen[1].y == before.y);          // the mouse moves the pointer now
    step({{0, 4800, 2400}}, false);
    CHECK(!button && seen[1].x == before.x && seen[1].y == before.y);
    step({{0, 4900, 2300}}, false);
    CHECK(seen[1].x > before.x && seen[1].x < before.x + 100 && seen[1].y > before.y && seen[1].y < before.y + 100);   // no jump
    step({}, false); rest(100);
    CHECK(down == 1 && touches == 2 && buttons == 1);
    step({{1, 9000, 6000}}, true, 5); step({{1, 9000, 6000}}, false);          // the second press of a double click
    step({}, false); CHECK(down == 1);
    rest(600);
    CHECK(!down && taps == 1 && touches == 2 && buttons == 2);                 // two presses, no tap
    step({{2, 100, 100}, {3, 900, 100}}, false, 2); step({{2, 100, 100}, {3, 900, 100}}, true, 5);   // the right button
    step({{3, 900, 100}}, false); CHECK(down == 1);
    step({}, false); CHECK(down == 1);
    rest(600); CHECK(!down && taps == 1 && touches == 3 && buttons == 3);
    step({{0, 1000, 1000}}, true, 100); step({{0, 9000, 1000}}, true, 100);     // a long drag, on to the edge and back
    for (int x = 9000; x <= 12000; x += 100) step({{0, x, 1000}}, false);
    const Seen inside = seen[1];
    for (int x = 12000; x >= 1000; x -= 100) step({{0, x, 1000}}, false);
    CHECK(seen[1].x == TrackpadFrames::MinX && seen[1].x < inside.x);
    step({{0, 1500, 1000}}, false); CHECK(seen[1].x > TrackpadFrames::MinX);
    step({}, false); CHECK(!down && taps == 1 && touches == 4);                // too long for a tap: ends at once
    step({}, true, 5); step({}, false); rest(600); CHECK(!down && touches == 4 && buttons == 5);   // a press without a finger
    step({{0, 5000, 5000}}, false, 5); step({}, false); CHECK(!down && taps == 2);
    // A hand that the pad takes for a finger first: no tap. A tap beside a hand that rests there stays one.
    step({{0, 500, 7000}}, false, 5); step({}, false, 5, 1); CHECK(down == 1 && held.palms == 1);
    step({}, false); rest(600); CHECK(!down && taps == 2);
    step({}, false, 100, 1); step({{1, 5000, 3000}}, false, 6, 1); step({}, false, 1, 1); CHECK(!down && taps == 3);
    step({}, false, 100, 1); CHECK(taps == 3 && held.palms == 1);
}

// Palms on the pad while someone types.
static void typing() {
    constexpr uint64_t ms = 1000;
    struct Run {
        TypingGuard g;
        HeldTouches h{12420, 7560};
        uint64_t key = 0; bool several = false;
        TouchFrame at(uint64_t us, std::vector<TouchFrame::Touch> t, bool button = false) {
            TouchFrame f;
            for (const auto &x : t) f.touch[f.count++] = x;
            f.button = button;
            g.filter(f, us, key, several);
            return f;
        }
    };
    const uint64_t t0 = 5000 * ms;
    {   // nobody types: nothing changes
        Run r;
        CHECK(r.at(t0, {{1, 6000, 3000}}).count == 1);
        r.key = t0 - 600 * ms; r.several = true;
        r.at(t0 + ms, {});
        TouchFrame f = r.at(t0 + 5 * ms, {{1, 6000, 3000}}, true);
        CHECK(f.count == 1 && f.button && !f.noTap && !r.g.touches && !r.g.presses);
    }
    {   // a palm that lands between keys, presses, and leaves
        Run r; r.key = t0; r.several = true;
        for (unsigned i = 0; i < 300; i += 5) {
            if (i % 100 == 0) r.key = t0 + i * ms;
            const TouchFrame f = r.at(t0 + (i + 40) * ms, {{2, 2000, int32_t(4000 + i)}}, i > 100 && i < 200);
            CHECK(!f.count && !f.button);
        }
        CHECK(!r.at(t0 + 345 * ms, {}).count && r.g.touches == 1 && r.g.presses == 1);
    }
    {   // one key alone: a finger that lands 250 ms later is one, also for a tap and a press
        Run r; r.key = t0;
        const TouchFrame f = r.at(t0 + 250 * ms, {{1, 6000, 3000}}, true);
        CHECK(f.count == 1 && f.button && !f.noTap);
    }
    {   // a finger that lands right after the last word points as soon as the typing is over, but is no tap
        Run r; r.key = t0; r.several = true;
        CHECK(!r.at(t0 + 400 * ms, {{1, 6000, 3000}}).count);
        const TouchFrame f = r.at(t0 + 505 * ms, {{1, 6010, 3000}});
        CHECK(f.count == 1 && f.noTap);
        CHECK(r.at(t0 + 600 * ms, {{1, 6500, 3000}}, true).button);
    }
    {   // a palm that stays after the typing: hidden while it rests, a finger once it moves on purpose
        Run r; r.key = t0; r.several = true;
        r.at(t0 + 10 * ms, {{1, 6000, 5000}});
        r.key = t0 + 100 * ms;
        for (unsigned i = 0; i < 9; ++i) CHECK(!r.at(t0 + (700 + 10 * i) * ms, {{1, int32_t(6000 + 100 * i), 5000}}).count);
        CHECK(r.at(t0 + 800 * ms, {{1, 7200, 5000}}).count == 1);
    }
    {   // a finger that points already goes on when a key comes, and its short touch is no tap
        Run r;
        CHECK(!r.at(t0, {{1, 6000, 3000}}).noTap);
        r.key = t0 + 20 * ms;
        TouchFrame f = r.at(t0 + 30 * ms, {{1, 6050, 3000}});
        CHECK(f.count == 1 && f.noTap);
        r.h.follow(f, t0 + 30 * ms);
        r.h.follow(r.at(t0 + 50 * ms, {}), t0 + 50 * ms);
        TouchFrame out;
        CHECK(r.h.waiting(t0 + 400 * ms, out) && out.count == 1);          // still down for macOS, so no tap
        CHECK(r.h.waiting(t0 + 600 * ms, out) && !out.count);
        CHECK(!r.at(t0 + 60 * ms, {{1, 6000, 3000}}, true).button);        // and no press right after a key
    }
    {   // a press that began before a key stays one
        Run r;
        r.at(t0, {{1, 6000, 3000}});
        CHECK(r.at(t0 + ms, {{1, 6000, 3000}}, true).button);
        r.key = t0 + 50 * ms; r.several = true;
        CHECK(r.at(t0 + 60 * ms, {{1, 6200, 3000}}, true).button);
        CHECK(!r.at(t0 + 70 * ms, {{1, 6200, 3000}}).button);
    }
}

int main() {
    Model m;
    GeniI2c<Model> bus(m);
    CHECK(bus.init());
    HidI2c<Model> dev(bus, 0x15);
    CHECK(dev.fetch(1));
    CHECK(dev.hid.vendor == 0x04f3 && dev.hid.product == 0x3315 && dev.hid.reportLength == 300 && dev.hid.maxInput == 18);
    CHECK(dev.powerOn() && dev.reset() && m.powers == 1 && m.resets == 1);
    uint8_t in[kMaxInput], got[kMaxReportDescriptor];
    CHECK(dev.input(in) == 0);                                  // the reset's empty answer
    CHECK(dev.reportDescriptor(got) && !memcmp(got, m.report.data(), 300));   // longer than the FIFO
    m.reply = {6, 0, 2, 1, 5, 0xfb}; m.reply.resize(18); m.replyAt = 0;
    CHECK(dev.input(in) == 4 && in[2] == 2 && in[3] == 1 && in[5] == 0xfb);
    m.reply.assign(18, 0xff); m.replyAt = 0;
    CHECK(dev.input(in) == -1);                                 // a length past the maximum
    const uint8_t touchMode = 3;
    uint8_t mode = 0;
    CHECK(dev.setFeature(3, &touchMode, 1) && m.mode == 3 && dev.getFeature(3, &mode, 1) && mode == 3 && !dev.setFeature(0, &touchMode, 1));
    const uint8_t high[15] = {'A', 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15};
    CHECK(dev.setHighFeature(0x5a, high, sizeof high) && m.greetings == 1 && !dev.setHighFeature(14, high, 1) && !dev.setHighFeature(0x5a, high, 64));
    uint8_t full[63], back[63] = {};
    for (unsigned i = 0; i < 63; ++i) full[i] = uint8_t(200 - i);
    CHECK(dev.setHighFeature(0x5a, full, 63) && dev.getHighFeature(0x5a, back, 63) && !memcmp(full, back, 63));
    CHECK(!dev.getHighFeature(14, back, 1) && !dev.getHighFeature(0x5a, back, 64));
    m.present = false; CHECK(!dev.fetch(1) && bus.failures); m.present = true; CHECK(dev.fetch(1));
    m.mute = true; CHECK(!dev.powerOn() && bus.timeouts == 1); m.mute = false; CHECK(dev.fetch(1));
    m.reg[GeniFwRevision / 4] = 1u << 8; CHECK(!bus.init());    // an engine that runs SPI
    m.reg[GeniFwRevision / 4] = 3u << 8; m.reg[GeniIfDisable / 4] = 1; CHECK(!bus.init());   // DMA only
    std::puts("A14 HID over I2C PASS");
    thumbs();
    touchpad();
    presses();
    typing();
    std::puts("A14 touchpad PASS");
}
