// SPDX-License-Identifier: BSD-2-Clause-Patent
// The A14's touchpad for macOS. A Windows precision touchpad says where each finger is. This finds those fields in its report
// descriptor and turns them into the frames of a MacBook's trackpad, from which macOS makes the pointer, scrolling, clicks and
// gestures, or, as the fallback, into the reports of a plain mouse with a wheel. No kernel dependency: tests/a14-input.cpp runs it.
// The descriptor items follow the HID 1.11 and Windows Precision Touchpad documents, the frame layout Linux hid-magicmouse.c and
// VoodooInput (no code copied).
#pragma once
#include <stdint.h>
#include <string.h>

namespace a14 {

constexpr unsigned kMaxTouches = 5;

struct Field {
    uint16_t at = 0;     // in bits, from the byte after the report ID
    uint8_t bits = 0;    // 0: the device does not have this field
    uint32_t read(const uint8_t *report, uint32_t length) const {
        uint32_t value = 0;
        if (at + bits > 8 * length) return 0;
        for (unsigned i = 0; i < bits; ++i) value |= uint32_t(report[(at + i) / 8] >> ((at + i) % 8) & 1) << i;
        return value;
    }
    int32_t readSigned(const uint8_t *report, uint32_t length) const {
        const uint32_t value = read(report, length);
        return bits && bits < 32 && (value >> (bits - 1)) ? int32_t(value | ~0u << bits) : int32_t(value);
    }
};

struct TouchpadLayout {
    // The touch report.
    uint8_t touchId = 0, slots = 0;
    struct Slot { Field confidence, tip, id, x, y; } slot[kMaxTouches];
    Field scan, count, button;
    uint32_t maxX = 0, maxY = 0, width = 0, height = 0;   // logical maxima, and the size in 0.01 mm
    // Feature reports: one byte that selects touchpad (3) or mouse (0) mode, and the switches for touches and the button.
    uint8_t modeId = 0, switchId = 0, switchValue = 0;
    // The report of the mouse mode in which the device starts.
    uint8_t mouseId = 0;
    Field left, right, mouseX, mouseY, wheel;

    bool touches() const { return touchId && slots && modeId && count.bits && maxX && maxY && width && height; }
    bool mouse() const { return mouseId && left.bits && mouseX.bits && mouseY.bits; }
};

// Every report of these devices has an ID. False: a malformed descriptor.
inline bool parseTouchpad(const uint8_t *map, uint32_t length, TouchpadLayout &out)
{
    enum : uint32_t { Mouse = 0x10002, X = 0x10030, Y = 0x10031, Wheel = 0x10038, Button1 = 0x90001, Button2 = 0x90002,
                      TouchPad = 0xd0005, Finger = 0xd0022, Tip = 0xd0042, Confidence = 0xd0047, ContactId = 0xd0051,
                      InputMode = 0xd0052, ContactCount = 0xd0054, ScanTime = 0xd0056, SurfaceSwitch = 0xd0057,
                      ButtonSwitch = 0xd0058 };
    struct Global { uint32_t page, logicalMax, physicalMax, unit, exponent, size, count; uint8_t id; } g = {}, saved[4];
    uint32_t usage[16], usages = 0, usageMin = 0, usageMax = 0, collection[16], depth = 0, stacked = 0, top = 0;
    uint16_t inputBits[256] = {}, featureBits[256] = {};
    bool finger = false;
    out = TouchpadLayout();

    // A size in 0.01 mm from a physical maximum in centimetres (unit 0x11) or inches (0x13).
    const auto hundredths = [&]() -> uint32_t {
        uint64_t v = uint64_t(g.physicalMax) * (g.unit == 0x11 ? 1000 : g.unit == 0x13 ? 2540 : 0);
        for (uint32_t e = g.exponent & 0xf; e >= 8 && e < 16; ++e) v /= 10;
        return v < 100000 ? uint32_t(v) : 0;
    };
    for (uint32_t at = 0; at < length;) {
        const uint8_t tag = map[at];
        if (tag == 0xfe) return false;   // long items do not occur in these devices
        const uint32_t size = (tag & 3) == 3 ? 4 : tag & 3;
        if (at + 1 + size > length) return false;
        uint32_t value = 0;
        for (uint32_t i = 0; i < size; ++i) value |= uint32_t(map[at + 1 + i]) << (8 * i);
        at += 1 + size;
        const uint32_t full = size == 4 ? value : g.page << 16 | value;   // a usage with its page
        switch (tag & 0xfc) {
        case 0x04: g.page = value; continue;
        case 0x24: g.logicalMax = value; continue;
        case 0x44: g.physicalMax = value; continue;
        case 0x54: g.exponent = value; continue;
        case 0x64: g.unit = value; continue;
        case 0x74: g.size = value; continue;
        case 0x84: g.id = uint8_t(value); continue;
        case 0x94: g.count = value; continue;
        case 0xa4: if (stacked == 4) return false; saved[stacked++] = g; continue;
        case 0xb4: if (!stacked) return false; g = saved[--stacked]; continue;
        case 0x08: if (usages < 16) usage[usages++] = full; continue;
        case 0x18: usageMin = full; continue;
        case 0x28: usageMax = full; continue;
        case 0xa0:
            if (depth == 16) return false;
            collection[depth] = usages ? usage[usages - 1] : 0;
            if (!depth) top = collection[0];
            else if (top == TouchPad && collection[depth] == Finger && !finger) { finger = true; ++out.slots; }
            ++depth;
            break;
        case 0xc0:
            if (!depth) return false;
            if (collection[--depth] == Finger) finger = false;
            break;
        case 0x80: case 0xb0: {   // Input, Feature
            if (g.size > 32 || g.count > 4096) return false;
            uint16_t &bits = (tag & 0xfc) == 0x80 ? inputBits[g.id] : featureBits[g.id];
            for (uint32_t i = 0; i < g.count; ++i, bits = uint16_t(bits + g.size)) {
                if (value & 1) continue;   // constant
                const uint32_t u = usageMax ? (usageMin + i <= usageMax ? usageMin + i : 0)
                                            : usages ? usage[i < usages ? i : usages - 1] : 0;
                Field f;
                f.at = bits;
                f.bits = uint8_t(g.size);
                if ((tag & 0xfc) == 0xb0) {
                    if (u == InputMode) out.modeId = g.id;
                    if (u == SurfaceSwitch || u == ButtonSwitch) {
                        if (bits < 8) { out.switchId = g.id; out.switchValue |= uint8_t(1u << bits); }
                    }
                } else if (top == Mouse) {
                    if (u == Button1) { out.left = f; out.mouseId = g.id; }
                    if (u == Button2) out.right = f;
                    if (u == X) out.mouseX = f;
                    if (u == Y) out.mouseY = f;
                    if (u == Wheel) out.wheel = f;
                } else if (top == TouchPad) {
                    if (finger && out.slots <= kMaxTouches) {
                        TouchpadLayout::Slot &s = out.slot[out.slots - 1];
                        if (u == Tip) { s.tip = f; out.touchId = g.id; }
                        if (u == Confidence) s.confidence = f;
                        if (u == ContactId) s.id = f;
                        if (u == X) { s.x = f; out.maxX = g.logicalMax; out.width = hundredths(); }
                        if (u == Y) { s.y = f; out.maxY = g.logicalMax; out.height = hundredths(); }
                    } else if (!finger) {
                        if (u == ScanTime) out.scan = f;
                        if (u == ContactCount) out.count = f;
                        if (u == Button1) out.button = f;
                    }
                }
            }
            break;
        }
        default: break;   // Output, and the items that do not matter here
        }
        if ((tag & 0x0c) == 0) usages = usageMin = usageMax = 0;   // a main item ends the local ones
    }
    if (out.slots > kMaxTouches) out.slots = kMaxTouches;
    return !depth;
}

// The fingers on the pad, in 0.01 mm from its top left corner.
struct TouchFrame {
    struct Touch { uint8_t id; int32_t x, y; } touch[kMaxTouches];
    unsigned count = 0;
    bool button = false;
    uint16_t scan = 0;     // the device's clock, in 0.1 ms
    uint16_t palms = 0;    // a bit for the ID of each contact on the pad that the pad takes for a palm
    bool noTap = false;    // this touch must not look like a tap, even when it is short
};

// report starts at its ID.
inline bool readTouches(const TouchpadLayout &l, const uint8_t *report, uint32_t length, TouchFrame &out)
{
    if (length < 2 || report[0] != l.touchId) return false;
    ++report;
    --length;
    out.count = 0;
    out.palms = 0;
    out.noTap = false;
    out.button = l.button.read(report, length);
    out.scan = uint16_t(l.scan.read(report, length));
    uint32_t used = l.count.read(report, length);
    if (used > l.slots) used = l.slots;
    for (uint32_t i = 0; i < used; ++i) {
        const TouchpadLayout::Slot &s = l.slot[i];
        // Without the confidence bit the pad itself takes the contact for a palm.
        if (!s.tip.read(report, length)) continue;
        if (s.confidence.bits && !s.confidence.read(report, length)) {
            out.palms |= uint16_t(1u << (s.id.read(report, length) & 15));
            continue;
        }
        TouchFrame::Touch &t = out.touch[out.count++];
        t.id = uint8_t(s.id.read(report, length));
        t.x = int32_t(uint64_t(s.x.read(report, length)) * l.width / l.maxX);
        t.y = int32_t(uint64_t(s.y.read(report, length)) * l.height / l.maxY);
    }
    return true;
}

// Which of the fingers is the thumb, or -1. Apple's pads say it, this one does not, and macOS needs it for the pinches with four fingers and to scroll beside a resting thumb.
// Beside one or two fingers a thumb rests far below them. With more it lies below the line through the others, and near the middle of the hand if it is close: a little finger can be as low, but only at the end of the row.
inline int thumbOf(const TouchFrame::Touch *t, uint32_t count)
{
    if (count < 2) return -1;
    uint32_t low = 0;
    for (uint32_t i = 1; i < count; ++i) if (t[i].y > t[low].y) low = i;
    int64_t x = 0, y = 0, xx = 0, xy = 0;
    int32_t next = INT32_MIN, left = INT32_MAX, right = INT32_MIN;
    const int64_t n = count - 1;
    for (uint32_t i = 0; i < count; ++i) {
        if (i == low) continue;
        x += t[i].x; y += t[i].y; xx += int64_t(t[i].x) * t[i].x; xy += int64_t(t[i].x) * t[i].y;
        if (t[i].y > next) next = t[i].y;
        if (t[i].x < left) left = t[i].x;
        if (t[i].x > right) right = t[i].x;
    }
    const int32_t below = t[low].y - next;
    if (count < 4) return below >= 2500 ? int(low) : -1;
    if (right - left < 1000) return -1;   // a hand from the side
    const int64_t line = (y + (n * xy - x * y) * (n * t[low].x - x) / (n * xx - x * x)) / n, under = t[low].y - line;
    const bool inside = t[low].x >= left - 800 && t[low].x <= right + 800;
    return (below >= 2000 && under >= 2000) || (inside && below >= 800 && under >= 800) ? int(low) : -1;
}

// The trackpad's side: the feature reports that macOS reads, and the input report 0x31 of a Magic Trackpad on Bluetooth.
class TrackpadFrames {
    struct Finger { bool down = false; uint8_t id = 0; int32_t x = 0, y = 0; bool thumb = false; } fingers[kMaxTouches];
    uint32_t clock = 0, sent = 0, landed = 0;    // 0.1 ms
    uint64_t lastUs = 0;
    uint16_t lastScan = 0;
    bool button = false, touching = false;
    const uint32_t width, height;    // 0.01 mm

    static void stamp(uint8_t *r, uint32_t ms, bool pressed) {
        r[0] = 0x31;
        r[1] = uint8_t(ms << 3 | 4 | (pressed ? 1 : 0));
        r[2] = uint8_t(ms >> 5);
        r[3] = uint8_t(ms >> 13);
    }
    enum State : uint32_t { None = 0, Make = 3, Touching = 4, Gone = 7 };
    // Position in the 13-bit units of that trackpad (its own range, over the whole of this pad), y upwards.
    void put(uint8_t *f, unsigned slot, State state) const {
        const Finger &finger = fingers[slot];
        const int32_t x = MinX + int32_t(int64_t(finger.x) * (MaxX - MinX) / int32_t(width)),
                      y = MaxY - int32_t(int64_t(finger.y) * (MaxY - MinY) / int32_t(height));
        const uint32_t type = state == None ? 0 : finger.thumb ? 1 : 2 + slot % 4;   // thumb, or index finger to little finger
        const uint32_t word = (uint32_t(x) & 0x1fff) | (uint32_t(y) & 0x1fff) << 13 | type << 26 | uint32_t(state) << 29;
        const bool on = state == Make || state == Touching;
        f[0] = uint8_t(word); f[1] = uint8_t(word >> 8); f[2] = uint8_t(word >> 16); f[3] = uint8_t(word >> 24);
        f[4] = f[5] = on ? 20 : 0;   // the contact's axes, size and pressure: this pad measures none of them
        f[6] = on ? 10 : 0;
        f[7] = on ? 5 : 0;
        f[8] = uint8_t((slot + 1) | 4u << 5);   // upright
    }

public:
    // A mouse, which is what Apple's driver looks for, and the frames.
    static constexpr uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xa1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x95, 0x05, 0x81, 0x03,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0,
        0x06, 0x00, 0xff, 0x09, 0x0c, 0xa1, 0x01, 0x85, 0x31, 0x09, 0x0c, 0x15, 0x00, 0x26, 0xff, 0x00,
        0x75, 0x08, 0x95, 0x66, 0x81, 0x02, 0xc0};
    static constexpr int32_t MinX = -3678, MaxX = 3934, MinY = -2587, MaxY = 2478;
    static constexpr uint32_t kReport = 4 + 9 * kMaxTouches, kInterval = 60;   // at most one frame in 6 ms: Apple's pads send 120/s
    uint32_t frames = 0, skipped = 0;

    TrackpadFrames(uint32_t w, uint32_t h) : width(w), height(h) {}

    // Answers GET_REPORT. Returns the length with the ID, or 0 for a report this trackpad does not have.
    static uint32_t feature(uint8_t id, uint32_t width, uint32_t height, bool active, uint8_t out[24]) {
        static const uint8_t family[] = {0xd1, 0x81}, sensor[] = {0xd3, 0x01, 0x16, 0x1e, 0x03, 0x95, 0x00, 0x14, 0x1e, 0x62, 0x05, 0, 0},
            region[] = {0xd0, 0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00, 0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00},
            regionParameters[] = {0xa1, 0, 0, 0x05, 0, 0xfc, 0x01}, none[] = {0x7f, 0, 0, 0, 0}, version[] = {0xc8, 0x08};
        const auto copy = [&](const uint8_t *from, uint32_t n) { memcpy(out, from, n); return n; };
        switch (id) {
        case 0x02: out[0] = 2; out[1] = active; return 2;
        case 0xd1: return copy(family, sizeof family);
        case 0xd3: return copy(sensor, sizeof sensor);
        case 0xd0: return copy(region, sizeof region);
        case 0xa1: return copy(regionParameters, sizeof regionParameters);
        case 0x7f: return copy(none, sizeof none);
        case 0xc8: return copy(version, sizeof version);
        case 0xd9: {
            // The size in 0.01 mm, then the corners in half units with y from the bottom edge.
            const int32_t v[4] = {2 * MinX, 2 * MinY + 5000, 2 * MaxX, 2 * MaxY + 5000};
            out[0] = 0xd9;
            for (unsigned i = 0; i < 4; ++i) { out[1 + i] = uint8_t(width >> (8 * i)); out[5 + i] = uint8_t(height >> (8 * i)); }
            for (unsigned i = 0; i < 4; ++i) { out[9 + 2 * i] = uint8_t(v[i]); out[10 + 2 * i] = uint8_t(v[i] >> 8); }
            return 17;
        }
        default: return 0;
        }
    }

    // Takes the pad's next report and sends what follows from it: send(bytes, length).
    template <class Send> void push(const TouchFrame &frame, uint64_t us, Send send) {
        // The pad's own clock has no jitter from the bus, but wraps after 6.5 s and may rest between touches.
        const uint32_t host = us - lastUs < 100000000 ? uint32_t((us - lastUs) / 100) : 1000000, own = uint16_t(frame.scan - lastScan);
        clock += touching && own >= 10 && own < 500 && host < 1000 ? own : host ? host : 1;
        lastUs = us;
        lastScan = frame.scan;

        uint8_t report[kReport];
        uint32_t length = 4;
        bool seen[kMaxTouches] = {}, made[kMaxTouches] = {}, change = frame.button != button, active = false;
        for (unsigned pass = 0; pass < 2; ++pass)    // the known fingers first, then new ones into the free places
            for (unsigned i = 0; i < frame.count; ++i) {
                const TouchFrame::Touch &t = frame.touch[i];
                int at = -1;
                for (unsigned k = 0; k < kMaxTouches && at < 0; ++k) if (fingers[k].down && fingers[k].id == t.id) at = int(k);
                if (pass)
                    for (unsigned k = 0; k < kMaxTouches && at < 0; ++k) if (!fingers[k].down && !seen[k]) { at = int(k); made[k] = change = true; }
                if (at < 0) continue;
                seen[at] = true;
                fingers[at] = Finger{true, t.id, t.x, t.y, !made[at] && fingers[at].thumb};
                if (made[at]) landed = clock;
            }
        // A hand lands within a few frames. After that each finger keeps what it is.
        if (frame.count && clock - landed < 1000) {
            const int thumb = thumbOf(frame.touch, frame.count);
            for (Finger &f : fingers) f.thumb = f.down && thumb >= 0 && f.id == frame.touch[thumb].id;
        }
        for (unsigned k = 0; k < kMaxTouches; ++k) if (fingers[k].down && !seen[k]) change = true;
        if (!change && !frame.count) return;
        if (!change && clock - sent < kInterval) { ++skipped; return; }

        int last = -1;
        for (unsigned k = 0; k < kMaxTouches; ++k) {
            if (!fingers[k].down) continue;
            put(report + length, k, !seen[k] ? Gone : made[k] ? Make : Touching);
            length += 9;
            if (!seen[k]) { fingers[k].down = false; last = int(k); }
            else active = true;
        }
        button = frame.button;
        const auto post = [&](uint32_t n) { stamp(report, clock / 10, button); send(report, n); ++frames; };
        post(length);
        if (!active && last >= 0) {
            // The last finger left: how the trackpad ends a touch.
            clock += 100;
            post(length);
            for (uint32_t at = 4; at < length; at += 9) put(report + at, (report[at + 8] & 0xf) - 1, None);
            post(length);
            clock += 100;
            post(4);
        }
        sent = clock;
        touching = active;
    }
};

// Palms that brush the pad while someone types. The pad does not mark them, so the time of the last key decides. A contact that lands
// while someone types does not exist for macOS, and a press then is none. When the typing stops, a contact that landed after the last
// key, or that moves on purpose, becomes a finger, but never a tap. A finger that was there before the key goes on pointing.
class TypingGuard {
    struct Contact { bool down, hidden, noTap, resting; int32_t x, y; uint64_t landedUs; } contacts[16] = {};
    bool button = false, noPress = false;
public:
    static constexpr uint64_t kKeyUs = 200000, kTypingUs = 500000, kPauseUs = 1000000;   // after one key, after several, between them
    static constexpr int32_t kOnPurpose = 1000;                                          // 0.01 mm
    uint32_t touches = 0, presses = 0;                                                   // that macOS did not get

    void filter(TouchFrame &f, uint64_t us, uint64_t keyUs, bool typing) {
        // A key newer than this report counts as now.
        const uint64_t since = !keyUs ? ~0ull : us > keyUs ? us - keyUs : 0;
        const bool busy = since < (typing ? kTypingUs : kKeyUs);
        if (f.button && !button) {
            noPress = since < kKeyUs || (busy && !f.count);
            bool finger = !busy;
            for (unsigned i = 0; i < f.count; ++i) {
                const Contact &c = contacts[f.touch[i].id & 15];
                finger |= c.down && !c.hidden;
            }
            noPress |= !finger;
            presses += noPress;
        }
        button = f.button;
        if (noPress) f.button = false;

        uint16_t here = 0;
        unsigned kept = 0;
        for (unsigned i = 0; i < f.count; ++i) {
            const TouchFrame::Touch t = f.touch[i];
            Contact &c = contacts[t.id & 15];
            here |= uint16_t(1u << (t.id & 15));
            if (!c.down) {
                c = {true, busy, false, false, t.x, t.y, us};
                touches += busy;
            }
            c.noTap |= busy || (keyUs && keyUs >= c.landedUs);
            if (c.hidden && !busy) {
                if (!c.resting) { c.resting = true; c.x = t.x; c.y = t.y; }
                const int64_t dx = t.x - c.x, dy = t.y - c.y;
                if (keyUs < c.landedUs || dx * dx + dy * dy > int64_t(kOnPurpose) * kOnPurpose) c.hidden = false;
            } else if (busy) c.resting = false;
            if (c.hidden) continue;
            f.noTap |= c.noTap;
            f.touch[kept++] = t;
        }
        f.count = kept;
        for (unsigned k = 0; k < 16; ++k) if (!(here >> k & 1)) contacts[k].down = false;
    }
};

// What the trackpad sees of a press. A plain mouse carries the button, and the motion while it is down. To the trackpad the fingers
// lie still with its button down, then go on from where they lay. macOS clicks for a tap, and a quick press looks like one, so a touch
// with a press in it stays down until it is too old for that. So does one that the pad has taken for a finger first and for a palm then. A finger that lands meanwhile, as in a double click, continues it.
class HeldTouches {
    struct Finger { enum : uint8_t { Up, Down, Left } state; uint8_t id; int32_t x, y, dx, dy; } fingers[kMaxTouches] = {};
    uint64_t landedUs = 0;
    uint16_t lastScan = 0;
    bool pressed = false, held = false;    // the button in the last report, and whether this touch must not look like a tap
    const int32_t width, height;

    // Where the trackpad has the finger: still, or moving with it. At the edge it follows as soon as the finger turns around.
    void place(Finger &f, const TouchFrame::Touch &t, bool still) {
        if (!still) {
            f.x = t.x + f.dx < 0 ? 0 : t.x + f.dx > width ? width : t.x + f.dx;
            f.y = t.y + f.dy < 0 ? 0 : t.y + f.dy > height ? height : t.y + f.dy;
        }
        f.dx = f.x - t.x;
        f.dy = f.y - t.y;
    }
    TouchFrame frame() const {
        TouchFrame out;
        out.button = pressed;
        out.scan = lastScan;
        for (unsigned k = 0; k < kMaxTouches; ++k)
            if (fingers[k].state != Finger::Up) out.touch[out.count++] = {uint8_t(k), fingers[k].x, fingers[k].y};
        return out;
    }

public:
    static constexpr uint64_t kTapUs = 500000;   // macOS takes no touch this long for a tap
    uint32_t palms = 0;                          // fingers that became palms

    HeldTouches(uint32_t w, uint32_t h) : width(int32_t(w)), height(int32_t(h)) {}
    void reset() {
        for (Finger &f : fingers) f = Finger();
        pressed = held = false;
    }
    TouchFrame follow(const TouchFrame &now, uint64_t us) {
        bool touching = false, seen[kMaxTouches] = {};
        for (const Finger &f : fingers) touching |= f.state != Finger::Up;
        if (!touching) { landedUs = us; held = false; }
        const bool still = now.button || pressed;
        held |= now.button || now.noTap;
        for (const Finger &f : fingers)
            if (f.state == Finger::Down && now.palms >> (f.id & 15) & 1) { held = true; ++palms; }
        for (unsigned pass = 0; pass < 3; ++pass)    // the fingers it knows, then a place that a finger left, then a free one
            for (unsigned i = 0; i < now.count; ++i) {
                const TouchFrame::Touch &t = now.touch[i];
                int at = -1;
                for (unsigned k = 0; k < kMaxTouches; ++k) if (seen[k] && fingers[k].id == t.id) at = -2;
                for (unsigned k = 0; k < kMaxTouches && at == -1; ++k) {
                    const Finger &f = fingers[k];
                    if (!seen[k] && (pass == 0 ? f.state == Finger::Down && f.id == t.id :
                                     f.state == (pass == 1 ? Finger::Left : Finger::Up))) at = int(k);
                }
                if (at < 0) continue;
                Finger &f = fingers[at];
                seen[at] = true;
                if (pass == 2) f.x = t.x, f.y = t.y, f.dx = f.dy = 0;
                f.state = Finger::Down;
                f.id = t.id;
                place(f, t, still || pass == 1);
            }
        // Only a touch as a whole can be a tap: it is enough that the last finger stays.
        int last = -1;
        bool any = false;
        for (unsigned k = 0; k < kMaxTouches; ++k) {
            any |= seen[k];
            if (!seen[k] && fingers[k].state != Finger::Up) last = int(k);
        }
        const bool stay = !any && held && (now.button || us - landedUs < kTapUs);
        for (unsigned k = 0; k < kMaxTouches; ++k) if (!seen[k]) fingers[k].state = stay && int(k) == last ? Finger::Left : Finger::Up;
        pressed = now.button;
        lastScan = now.scan;
        return frame();
    }
    // True while a finger that left the pad is still down for the trackpad. out is the next frame, without it once the time is over.
    bool waiting(uint64_t us, TouchFrame &out) {
        bool left = false;
        for (const Finger &f : fingers) left |= f.state == Finger::Left;
        if (!left) return false;
        if (!pressed && us - landedUs >= kTapUs) for (Finger &f : fingers) f.state = Finger::Up;
        out = frame();
        return true;
    }
};

// Which button a press is: the choices of Settings > Trackpad. On a Mac the recognizer decides that, but for this pad a plain mouse has
// the button. A thumb that presses while another finger points is no second finger: it lies well below the others.
struct ClickRule {
    enum Corner : uint8_t { NoCorner = 0, LeftCorner = 1, RightCorner = 2 };     // the values of TrackpadCornerSecondaryClick
    static constexpr int32_t kThumbBelow = 2500;     // 0.01 mm; two fingers side by side are about 15 mm apart in height at most
    bool two = true;                                 // TrackpadRightClick: a press with two fingers
    uint8_t corner = NoCorner;
    int32_t width = 0, height = 0;

    uint8_t button(const TouchFrame &f) const {
        const TouchFrame::Touch *low = nullptr;
        int32_t next = -1;                           // the lowest of the others
        for (unsigned i = 0; i < f.count; ++i) {
            const TouchFrame::Touch &t = f.touch[i];
            if (!low || t.y > low->y) {
                if (low) next = low->y;
                low = &t;
            } else if (t.y > next) next = t.y;
        }
        const unsigned fingers = f.count >= 2 && low->y - next > kThumbBelow ? f.count - 1 : f.count;
        if (fingers >= 2) return two ? 2 : 1;
        const bool bottom = low && height && low->y > height * 2 / 3;
        if (bottom && corner == RightCorner && low->x > width * 2 / 3) return 2;
        if (bottom && corner == LeftCorner && low->x < width / 3) return 2;
        return 1;
    }
};

// A plain mouse with 16-bit motion at 400 counts per inch and a wheel.
class TouchMouse {
    int64_t x = 0, y = 0, scroll = 0;     // in 1/65536 of a count
    TouchFrame last;
    uint64_t sentUs = 0;
    uint8_t buttons = 0, sentButtons = 0;

    static int32_t take(int64_t &sum, int32_t most) {
        int64_t whole = sum / 65536;
        if (whole > most) whole = most;
        if (whole < -most) whole = -most;
        sum -= whole * 65536;
        return int32_t(whole);
    }
    const TouchFrame::Touch *before(uint8_t id) const {
        for (unsigned i = 0; i < last.count; ++i) if (last.touch[i].id == id) return &last.touch[i];
        return nullptr;
    }

public:
    ClickRule rule;
    static constexpr uint32_t kReport = 7, kIntervalUs = 7500;
    static constexpr uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xa1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x95, 0x05, 0x81, 0x03,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
        0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xc0, 0xc0};

    // One finger moves the pointer, two scroll. The rule says which button a press is.
    void touches(const TouchFrame &now) {
        bool same = now.count == last.count;
        for (unsigned i = 0; i < now.count && same; ++i) same = before(now.touch[i].id) != nullptr;
        if (same && now.count) {
            // The finger that moved most, so that one can hold the button while another drags.
            int32_t dx = 0, dy = 0, sum = 0;
            for (unsigned i = 0; i < now.count; ++i) {
                const TouchFrame::Touch &t = now.touch[i], &b = *before(t.id);
                const int32_t mx = t.x - b.x, my = t.y - b.y;
                sum += my;
                if (int64_t(mx) * mx + int64_t(my) * my > int64_t(dx) * dx + int64_t(dy) * dy) { dx = mx; dy = my; }
            }
            if (now.count == 1 || now.button) {
                x += int64_t(dx) * 65536 * 400 / 2540;
                y += int64_t(dy) * 65536 * 400 / 2540;
            } else if (now.count == 2) scroll -= int64_t(sum) * 65536 / 2 / 250;    // a wheel step for every 2.5 mm
        }
        if (now.button != last.button) buttons = now.button ? rule.button(now) : 0;
        last = now;
    }
    // A report of the pad's own mouse mode, from its ID on.
    void motion(const TouchpadLayout &l, const uint8_t *report, uint32_t length) {
        if (length < 2 || report[0] != l.mouseId) return;
        ++report;
        --length;
        x += int64_t(l.mouseX.readSigned(report, length)) * 65536;
        y += int64_t(l.mouseY.readSigned(report, length)) * 65536;
        scroll += int64_t(l.wheel.readSigned(report, length)) * 65536;
        buttons = uint8_t(l.left.read(report, length) | l.right.read(report, length) << 1);
    }
    void reset() { x = y = scroll = 0; last = TouchFrame(); buttons = 0; }
    // True when out holds a report to send. macOS sizes the pointer's speed by the motion in one report, so they keep one pace.
    bool report(uint64_t us, uint8_t out[kReport]) {
        const bool pressed = buttons != sentButtons;
        if (!pressed && us - sentUs < kIntervalUs) return false;
        const int32_t dx = take(x, 32767), dy = take(y, 32767), dw = take(scroll, 127);
        if (!pressed && !dx && !dy && !dw) return false;
        sentUs = us;
        sentButtons = buttons;
        out[0] = 1;
        out[1] = buttons;
        out[2] = uint8_t(dx); out[3] = uint8_t(dx >> 8);
        out[4] = uint8_t(dy); out[5] = uint8_t(dy >> 8);
        out[6] = uint8_t(dw);
        return true;
    }
};

// Tells whether macOS uses the trackpad: a moving pointer makes new pictures. A finger that crosses the pad while the screen stays
// the same, three times and never otherwise, means that it does not.
class PointerCheck {
    TouchFrame last;
    uint64_t startUs = 0;
    uint32_t travel = 0, startPictures = 0;
    bool one = false;
    static uint32_t size(int32_t v) { return uint32_t(v < 0 ? -v : v); }
public:
    uint32_t moved = 0, still = 0;
    bool ignored() const { return !moved && still >= 3; }
    void reset() { *this = PointerCheck(); }
    void push(const TouchFrame &now, uint32_t pictures, uint64_t us) {
        const bool single = now.count == 1 && !now.button;
        if (single && one && now.touch[0].id == last.touch[0].id)
            travel += size(now.touch[0].x - last.touch[0].x) + size(now.touch[0].y - last.touch[0].y);
        else {
            if (one && travel >= 2500 && us - startUs >= 150000) ++(pictures - startPictures >= 3 ? moved : still);
            travel = 0;
            startUs = us;
            startPictures = pictures;
        }
        one = single;
        last = now;
    }
};

}  // namespace a14
