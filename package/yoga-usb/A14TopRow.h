// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace a14 {

// The keys F1 to F6 are also mute, quieter, louder, the keyboard's light, darker and brighter. This keyboard sends the F key alone and the other one
// with fn, at least while its own setting (report 0x5a, d0 4e) is 0 (seen with a14-usb-26 and 27). So A14Input.cpp sets 0, and the two are
// swapped here, as on a Mac; fn and Esc swap them back.
//
// The reports: 2 is the letters (modifiers, a spare byte, six keys), 3 a consumer key (one 16-bit usage), and 0x5a ASUS's own, which has
// the brightness keys and the light's (hid-asus.c). macOS takes brightness only as a consumer key. It has no key like the light's, so that
// one is only counted here, for LightKey.
class TopRow {
    static constexpr uint32_t kLetters = 9;
    static constexpr uint8_t kLettersId = 2;  // from the keyboard's own map: 05 01 09 06 a1 01 85 02
    uint8_t letters[kLetters] = {kLettersId};  // the last such report, as the keyboard sent it
    uint8_t functionKey = 0;          // held with fn
    uint16_t media = 0;               // the consumer key macOS thinks is held
    bool vendorHeld = false;          // the key of the last 0x5a report

    static constexpr uint16_t kLight = 0x79;   // stands for the light's key in here, and is never sent

    uint16_t mediaOf(uint8_t key) const {
        switch (key) {
        case 0x3a: return 0xe2;   // F1, mute
        case 0x3b: return 0xea;   // F2, quieter
        case 0x3c: return 0xe9;   // F3, louder
        case 0x3d: return light ? kLight : 0;   // F4
        case 0x3e: return 0x70;   // F5, darker
        case 0x3f: return 0x6f;   // F6, brighter
        }
        return 0;
    }
    uint8_t keyOf(uint16_t usage) const {
        for (uint8_t key = 0x3a; key <= 0x3f; ++key) if (usage && mediaOf(key) == usage) return key;
        return 0;
    }
    template<class Send> void hold(uint16_t usage, Send &send) {
        if (usage == media) return;
        const uint16_t before = media == kLight ? 0 : media, now = usage == kLight ? 0 : usage;
        media = usage;
        if (usage == kLight) ++lightPresses;
        if (now == before) return;
        const uint8_t report[3] = {3, uint8_t(now), uint8_t(now >> 8)};
        send(report, sizeof report);
    }
    // The letters as macOS gets them. The media key among them, if any, goes out on its own.
    template<class Send> void sendLetters(Send &send, bool withMedia) {
        uint8_t report[kLetters];
        uint16_t usage = 0;
        uint8_t extra = functionKey;
        for (uint32_t i = 0; i < kLetters; ++i) {
            report[i] = letters[i];
            if (i < 3 || !swap) continue;
            if (const uint16_t found = mediaOf(report[i])) { usage = found; report[i] = 0; }
            if (!report[i] && extra) { report[i] = extra; extra = 0; }
        }
        send(report, sizeof report);
        if (withMedia) hold(usage, send);
    }
    // A media key that the keyboard sent, or 0 when it was let go.
    template<class Send> void fromKeyboard(uint16_t usage, Send &send) {
        const uint8_t key = swap ? keyOf(usage) : 0;
        if (key != functionKey) { functionKey = key; sendLetters(send, false); }
        if (!key) hold(usage, send);
    }
public:
    bool swap = true;
    bool light = false;               // F4 is the light's key
    uint32_t lightPresses = 0;

    // Takes one report from the keyboard, and calls send(report, length) with what macOS should get for it.
    template<class Send> void take(const uint8_t *report, uint32_t length, Send send) {
        if (length == kLetters && report[0] == kLettersId) {
            for (uint32_t i = 0; i < kLetters; ++i) letters[i] = report[i];
            sendLetters(send, swap);
        } else if (length == 3 && report[0] == 3) {
            fromKeyboard(uint16_t(report[1] | report[2] << 8), send);
        } else if (length > 1 && report[0] == 0x5a && (report[1] == 0x10 || report[1] == 0x20 || (light && report[1] == 0xc7))) {
            vendorHeld = true;
            fromKeyboard(report[1] == 0xc7 ? kLight : report[1] == 0x20 ? 0x6f : 0x70, send);
        } else if (length > 1 && report[0] == 0x5a) {
            if (vendorHeld) { vendorHeld = false; fromKeyboard(0, send); }
            if (report[1] == 0x4e) {
                fromKeyboard(0, send);
                swap = !swap;
            }
        } else send(report, length);
    }
};

}  // namespace a14
