// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace a14 {

// The light under the keys: off and three levels, set with report 0x5a of the keyboard (measured under Linux on this model:
// brittosaji19/asus-zenbook-a14-linux, fixes/fnkeys). macOS sees it as the keyboard light of a MacBook, a HID device of its own: corebrightnessd finds that by the usage
// of its first collection and by Apple's vendor ID, and then sets the level, its slider, and the dimming when nobody types.
//
// macOS calls set() and get() from its threads. The rest belongs to the thread that owns the keyboard's bus.
class KeyLight {
    static constexpr uint32_t kOn = 1u << 8, kTold = 1u << 9;
    static constexpr uint64_t kSettleUs = 100000, kAgainUs = 200000;
    static constexpr uint8_t kUnknown = 0xff, kTries = 5;
    uint32_t state = 1;        // bits 0 to 7 the level for when it is on, 1 to 3; kOn; kTold once somebody has chosen
    uint32_t asleep = 0, sleptOff = 0;
    uint32_t fades[2] = {};    // milliseconds; this keyboard has no fades, so they are only given back
    uint32_t heard = 0;        // the state that tries counts for
    uint64_t notBefore = 0;
    uint8_t shown = kUnknown, tries = 0;
    bool ready = false, slept = false;

    static uint32_t load(const uint32_t &at) { return __atomic_load_n(&at, __ATOMIC_ACQUIRE); }
    static void store(uint32_t &at, uint32_t value) { __atomic_store_n(&at, value, __ATOMIC_RELEASE); }
    static uint32_t word(const uint8_t *b) { return b[0] | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24; }
    static void put(uint8_t *b, uint32_t v) { for (uint32_t i = 0; i < 4; ++i) b[i] = uint8_t(v >> 8 * i); }
    // The level and the switch come in two reports, so each changes only its own bits.
    void change(uint32_t clear, uint32_t bits) {
        uint32_t old = load(state);
        while (!__atomic_compare_exchange_n(&state, &old, (old & ~clear) | bits, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    }
public:
    static constexpr uint8_t kLevels = 3;
    static constexpr uint32_t kLevelReport = 9, kSwitchReport = 6;
    // Apple's own map of such a light, with this keyboard's levels: report 1 is the level and its fade, report 3 on or off and its fade.
    static constexpr uint8_t descriptor[] = {
        0x06, 0x00, 0xff, 0x0a, 0x0f, 0x00, 0xa1, 0x01, 0x85, 0x01, 0x06, 0x70, 0xff, 0x09, 0x01, 0x16, 0x01, 0x00, 0x26, kLevels, 0x00,
        0x75, 0x20, 0x95, 0x01, 0xb1, 0x42, 0x09, 0x02, 0x66, 0x01, 0x10, 0x55, 0x0d, 0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00, 0x75, 0x20,
        0x95, 0x01, 0xb1, 0x42, 0x85, 0x03, 0x09, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0xb1, 0x42, 0x09, 0x04, 0x66, 0x01,
        0x10, 0x55, 0x0d, 0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00, 0x75, 0x20, 0x95, 0x01, 0xb1, 0x42, 0xc0};

    // A feature report from macOS, with its ID first.
    bool set(const uint8_t *report, uint32_t length) {
        if (length >= kLevelReport && report[0] == 1) {
            const uint32_t level = word(report + 1);
            if (!level || level > kLevels) return false;
            store(fades[0], word(report + 5));
            change(0xff, level | kTold);
        } else if (length >= kSwitchReport && report[0] == 3) {
            store(fades[1], word(report + 2));
            change(report[1] ? 0 : kOn, (report[1] ? kOn : 0) | kTold);
        } else return false;
        return true;
    }
    // Returns the length, or 0 for a report that there isn't.
    uint32_t get(uint8_t id, uint8_t *out) const {
        const uint32_t now = load(state);
        out[0] = id;
        if (id == 1) { put(out + 1, now & 0xff); put(out + 5, load(fades[0])); return kLevelReport; }
        if (id == 3) { out[1] = now & kOn ? 1 : 0; put(out + 2, load(fades[1])); return kSwitchReport; }
        return 0;
    }
    uint8_t wanted() const { const uint32_t now = load(state); return now & kOn ? uint8_t(now) : 0; }
    bool chosen() const { return load(state) & kTold; }
    // Without macOS.
    void force(uint8_t level) { change(level ? 0xff : kOn, level ? level | kOn | kTold : kTold); }

    // The keyboard keeps its power in a sleep, and the light with it.
    void sleep(bool on) { if (on) store(sleptOff, 0); store(asleep, on); }
    bool dark() const { return load(sleptOff); }

    // Brings the keyboard to the wanted level. send(bytes, count) sends report 0x5a, and says whether the keyboard took it.
    // Returns whether it sent something. Call often.
    template<class Send> bool tick(uint64_t us, Send send) {
        const bool sleeping = load(asleep);
        if (slept && !sleeping) { shown = kUnknown; ready = false; tries = 0; notBefore = us + kSettleUs; }
        if (sleeping && !slept) { tries = 0; notBefore = 0; }
        slept = sleeping;
        const uint32_t now = load(state);
        if (now != heard) { heard = now; tries = 0; }
        const uint8_t level = sleeping || !(now & kOn) ? 0 : uint8_t(now);
        // Until somebody chooses, the light stays as the firmware left it.
        if (!(now & kTold) || shown == level) { if (sleeping) store(sleptOff, 1); return false; }
        if (tries >= kTries || us < notBefore) return false;
        // After the power was off the keyboard takes no level before this.
        static constexpr uint8_t start[] = {0xd0, 0x8f, 0x01};
        const uint8_t set[] = {0xba, 0xc5, 0xc4, level};
        if (!ready) ready = send(start, uint32_t(sizeof start));
        if (ready && send(set, uint32_t(sizeof set))) { shown = level; tries = 0; }
        else { ready = false; ++tries; notBefore = us + kAgainUs; }
        return true;
    }
    uint8_t showing() const { return shown; }
};

// F4 goes from level to level, and after the last one to off. macOS has only a brighter and a dimmer key for this light, with 16 steps, so
// this presses them until macOS has set the next level: its slider and its picture on the screen then follow. When macOS does not answer,
// as before the login, the level is set without it.
class LightKey {
    static constexpr uint64_t kHoldUs = 20000, kAnswerUs = 400000;
    static constexpr uint32_t kPresses = 20, kFromOff = 2;
    uint64_t nextUs = 0, waitUs = 0;
    uint32_t presses = 0;
    uint8_t target = 0;
    bool active = false, down = false;
public:
    // Report 1: bit 0 is the brighter key, bit 1 the dimmer one, both on Apple's page for the keys of its laptops.
    static constexpr uint8_t descriptor[] = {
        0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x01, 0x06, 0xff, 0x00, 0x09, 0x08, 0x09, 0x09, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
        0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0xc0};
    uint32_t alone = 0;     // times that macOS did not answer

    void press(const KeyLight &light) {
        const uint8_t from = active ? target : light.wanted();
        target = from >= KeyLight::kLevels ? 0 : uint8_t(from + 1);
        presses = 0;
        waitUs = 0;
        active = true;
    }
    // key(bits) sends report 1.
    template<class Key> void tick(uint64_t us, KeyLight &light, Key key) {
        if ((!active && !down) || us < nextUs) return;
        nextUs = us + kHoldUs;
        if (down) { down = false; key(uint8_t(0)); return; }
        const uint8_t now = light.wanted();
        if (target ? now >= target : !now) { active = false; return; }
        if (us < waitUs) return;
        if (!light.chosen() || presses >= (now ? kPresses : kFromOff)) {
            ++alone;
            light.force(target);
            active = false;
            return;
        }
        ++presses;
        // From off, one step is the first level. More of them, while macOS is slow to answer, could end at the second.
        waitUs = now ? 0 : us + kAnswerUs;
        down = true;
        key(uint8_t(target ? 1 : 2));
    }
};

}  // namespace a14
