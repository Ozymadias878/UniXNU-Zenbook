// SPDX-License-Identifier: BSD-2-Clause-Patent
// The decisions of A14PowerButton.cpp, apart from the hardware so that tests/a14-sleep.cpp can run them.
#pragma once
#include <stdint.h>

namespace a14 {

// Where the power key is read: the real-time status of the PON peripheral 0x1300 in the PMK8550, which is device 0 on the first SPMI bus
// (pm8941-pwrkey.c, "qcom,pmk8350-pon"). Reads go through the arbiter's observer, version 7, as for the USB repeater (A14UsbPower.h).
// Nothing is ever written to the PMIC, so what a long hold does stays the firmware's: it turns the laptop off.
// Io: read(address), write(address, value), delay(us).
template<class Io>
struct PowerKey {
    static constexpr uint32_t kCore = 0x0c400000, kOwners = 0x0c42d000, kWatch = 0x0c440000;
    static constexpr uint32_t kUs = 0x013, kStatus = 0x10, kDown = 0x80;     // device 0, peripheral 0x13; PON_GEN3_KPDPWR_N_SET
    Io &io;
    int place = -1;
    uint32_t state = 0;     // the arbiter's last answer: 1 is done, 0 none at all, the rest are errors

    explicit constexpr PowerKey(Io &hardware) : io(hardware) {}

    // More than one place can stand for a peripheral, one for each owner. All can read; ours is the one that Linux takes.
    bool find() {
        place = -1;
        if (io.read(kCore) >> 28 != 7) return false;
        const uint32_t count = io.read(kCore + 4) & 0x7ff;
        for (uint32_t i = 0; i < count && i < 1024; ++i) {
            if ((io.read(kCore + 0x2000 + 4 * i) >> 8 & 0xfff) != kUs) continue;
            const bool ours = !(io.read(kOwners + 4 * i) & 7);
            if (place < 0 || ours) place = int(i);
            if (ours) break;
        }
        return place >= 0;
    }
    // The status byte, or -1.
    int status() {
        if (place < 0) return -1;
        const uint32_t at = kWatch + 0x20 * uint32_t(place);
        io.write(at, 1u << 27 | kStatus << 4);
        for (unsigned i = 0; i < 100; ++i) {
            state = io.read(at + 8);
            if (state) return state == 1 ? int(io.read(at + 0x18) & 0xff) : -1;
            io.delay(5);
        }
        return -1;
    }
};

// What a press means. The key counts only after it has been seen up, so one that is stuck does nothing, and neither does the rest of the
// press that ended a sleep. Down has to be read twice in a row. The action comes when the key goes up again: a longer hold is the
// PMIC's, which turns the laptop off, and a hold that is given up does nothing.
struct PowerPress {
    enum Action : uint8_t { None, Sleep, Light };
    static constexpr uint64_t kLongest = 2000, kPause = 3000, kBounce = 500, kGiveUp = 60000;     // ms
    bool armed = false, seen = false, down = false, wasDark = false;
    bool going = false, wished = false;     // on the way to a sleep; pressed since then, so the sleep is to end at once
    uint64_t wentAt = 0;
    uint64_t since = 0, from = 0;     // the press began; presses count from this time on
    uint32_t held = 0;                // how long the last one was

    // No press counts until the key is up and the pause is over: macOS needs seconds for a sleep and for a wake, and an impatient second
    // press would undo the first.
    void pause(uint64_t now) {
        armed = seen = down = going = wished = false;
        from = now + kPause;
    }
    // The screen goes black at once, but macOS needs about six seconds until the laptop sleeps, and nothing stops it on the way. A press in
    // that time asks for the screen back. It is kept, and the first look in the sleep ends it.
    void goes(uint64_t now) {
        if (going) return;
        pause(now);
        going = true;
        wentAt = now;
        from = now + kBounce;
    }
    // The sleep did not come about.
    Action stays(uint64_t now) {
        if (!going) return None;
        const bool light = wished;
        pause(now);
        return light ? Light : None;
    }
    // Look again soon instead of at the next pass.
    bool unsure() const { return seen && !down; }

    Action step(bool nowDown, uint64_t now, bool dark) {
        if (going && now - wentAt > kGiveUp) return stays(now);
        if (!nowDown) {
            const bool was = down;
            seen = down = false;
            armed = now >= from;
            if (!was) return None;
            held = uint32_t(now - since);
            if (going || held > kLongest) return None;
            if (wasDark) return Light;
            goes(now);
            return Sleep;
        }
        if (!armed || down) return None;
        if (seen) {
            down = true;
            if (going) wished = true;
            return None;
        }
        seen = true;
        since = now;
        wasDark = dark;
        return None;
    }

    // Asleep: each look of the last core. The key has to have been up since the press that began the sleep.
    bool upInSleep = false;
    void asleep() { upInSleep = armed; }
    bool wakes(bool nowDown) {
        if (!nowDown) upInSleep = true;
        return wished || (nowDown && upInSleep);
    }
};

// Whether macOS has turned the screen black, from the counts of black screens and of pictures shown.
struct Darkness {
    uint32_t blacks = 0, pictures = 0;
    bool dark = false;
    bool step(uint32_t nowBlacks, uint32_t nowPictures) {
        if (nowBlacks != blacks) dark = true;
        else if (nowPictures != pictures) dark = false;
        blacks = nowBlacks;
        pictures = nowPictures;
        return dark;
    }
};

// macOS wakes at the button but leaves the screen off until the user does something, and only events of a keyboard, mouse or trackpad count
// as that. So the button also taps Shift, which types nothing. The tap may come before macOS listens again after a sleep, so another
// follows until a picture is shown.
struct ScreenOn {
    static constexpr uint32_t kTaps = 4;
    static constexpr uint64_t kWait[kTaps + 1] = {300, 1000, 1500, 2000, 2000};     // ms before each tap, and after the last
    enum News : uint8_t { None, Tap, Shown, Failed };
    bool on = false;
    uint32_t taps = 0, pictures = 0;
    uint64_t began = 0, last = 0;

    void begin(uint64_t now) {
        on = true;
        taps = 0;
        began = last = now;
    }
    News step(uint64_t now, uint32_t nowPictures) {
        if (!on) return None;
        if (taps && nowPictures != pictures) {
            on = false;
            return Shown;
        }
        if (now - last < kWait[taps]) return None;
        if (taps == kTaps) {
            on = false;
            return Failed;
        }
        if (!taps) pictures = nowPictures;
        ++taps;
        last = now;
        return Tap;
    }
};

// One tap of the left Shift key among the keyboard's own reports (A14TopRow.h has their form). With a key held there is somebody already,
// and the tap would let go of it. A report of the keyboard ends the tap, because it says itself which keys are down.
struct ShiftTap {
    static constexpr uint64_t kHeldUs = 40000;
    uint32_t done = 0;
    bool down = false;
    uint64_t since = 0;

    void reported() { down = false; }
    template<class Send> void step(uint32_t asked, bool keysHeld, uint64_t us, Send send) {
        uint8_t report[9] = {2};
        if (down) {
            if (us - since < kHeldUs) return;
            down = false;
            send(report, sizeof report);
        } else if (asked != done) {
            done = asked;
            if (keysHeld) return;
            down = true;
            since = us;
            report[1] = 2;
            send(report, sizeof report);
        }
    }
};

}  // namespace a14
