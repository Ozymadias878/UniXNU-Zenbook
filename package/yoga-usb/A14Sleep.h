// SPDX-License-Identifier: BSD-2-Clause-Patent
// The decisions of A14Sleep.cpp, apart from the hardware so that tests/a14-sleep.cpp can run them.
#pragma once
#include <stdint.h>

namespace a14 {

// The lid sensor while the system is awake. Two equal readings in a row count. A sensor that has never read open may be broken or absent,
// and is not believed: it would send the laptop to sleep as soon as it has started.
struct LidWatch {
    enum Message : uint8_t { None, Closed, Opened };
    bool trusted = false;    // it has read open
    bool closed = false;     // what macOS was told last
    bool same = false, last = false;     // whether there is a reading, and which

    Message step(bool nowClosed) {
        const bool again = same && nowClosed == last;
        same = true;
        last = nowClosed;
        if (!again) return None;
        if (!nowClosed) trusted = true;
        if (!trusted || nowClosed == closed) return None;
        closed = nowClosed;
        return closed ? Closed : Opened;
    }
};

// What ends a sleep. An open lid does when it was closed before; a key or a touch does while the lid is open, because a closed lid can press
// both. So does the power button, and a USB device, which asks for it only by a mouse that moves or a key. The touch that chose Sleep may still wait to be read, so the touchpad counts only after it has been quiet for a second.
struct WakeWatch {
    enum Cause : uint8_t { Nothing, Lid, Key, Touch, Usb, Timer, Button };
    static constexpr uint8_t kQuiet = 10;
    bool lidTrusted = false, wasClosed = false;
    uint8_t open = 0, quiet = 0;
    uint32_t ticks = 0, limit = 0;     // limit: wake after so many ticks, for the emulator; 0 is never

    void begin(bool trusted, bool closedBefore) {
        lidTrusted = trusted;
        wasClosed = trusted && closedBefore;
        open = quiet = 0;
        ticks = 0;
    }
    Cause step(bool lidClosed, bool keyWaiting, bool touchWaiting, bool usbWaiting = false, bool buttonDown = false) {
        if (limit && ++ticks >= limit) return Timer;
        if (lidTrusted && lidClosed) {
            wasClosed = true;
            open = quiet = 0;
            return Nothing;
        }
        if (wasClosed) return ++open >= 2 ? Lid : Nothing;
        if (keyWaiting) return Key;
        if (buttonDown) return Button;
        if (usbWaiting) return Usb;
        if (touchWaiting) {
            if (quiet >= kQuiet) return Touch;
            quiet = 0;
        } else if (quiet < kQuiet) ++quiet;
        return Nothing;
    }
};

// The wall clock across a sleep. The architectural counter goes on while the system sleeps, so it says how long that was. XNU asks for
// whole seconds and takes an answer before its own time for no sleep at all, so this rounds up.
struct WallClock {
    uint64_t microseconds = 0, counter = 0;     // the time and the counter at one moment; microseconds is 0 without one

    bool seconds(uint64_t nowCounter, uint64_t hz, uint64_t *out) const {
        if (!microseconds || !hz || nowCounter < counter) return false;
        const uint64_t passed = nowCounter - counter;
        const uint64_t us = microseconds + passed / hz * 1000000 + passed % hz * 1000000 / hz;
        *out = (us + 999999) / 1000000;
        return true;
    }
};

}  // namespace a14
