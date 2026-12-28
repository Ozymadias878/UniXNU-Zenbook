// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined tests/a14-sleep.cpp && ./a.out
#include "../package/yoga-usb/A14PowerButton.h"
#include "../package/yoga-usb/A14Sleep.h"
#include <cassert>
#include <cstdio>
using a14::LidWatch, a14::WakeWatch, a14::WallClock;

static void lid()
{
    // A sensor that always reads closed never sends the laptop to sleep.
    LidWatch dead;
    for (int i = 0; i < 100; ++i) assert(dead.step(true) == LidWatch::None);
    assert(!dead.trusted);

    // One reading is not enough, for the trust or for a message. Each change is told once.
    LidWatch w;
    assert(w.step(false) == LidWatch::None && !w.trusted);
    assert(w.step(false) == LidWatch::None && w.trusted);
    assert(w.step(true) == LidWatch::None);
    assert(w.step(false) == LidWatch::None);
    assert(w.step(true) == LidWatch::None);
    assert(w.step(true) == LidWatch::Closed && w.closed);
    for (int i = 0; i < 5; ++i) assert(w.step(true) == LidWatch::None);
    assert(w.step(false) == LidWatch::None);
    assert(w.step(false) == LidWatch::Opened && !w.closed);
    assert(w.step(false) == LidWatch::None);

    // Started with the lid closed: opening it is not news to macOS, closing it again is.
    LidWatch c;
    c.step(true);
    c.step(true);
    c.step(false);
    assert(c.step(false) == LidWatch::None && c.trusted);
    c.step(true);
    assert(c.step(true) == LidWatch::Closed);
}

static void wake()
{
    WakeWatch w;
    // Closed: keys do nothing, and opening wakes at the second look.
    w.begin(true, true);
    for (int i = 0; i < 1000; ++i) assert(w.step(true, i % 2, i % 3) == WakeWatch::Nothing);
    assert(w.step(false, false, false) == WakeWatch::Nothing);
    assert(w.step(true, false, false) == WakeWatch::Nothing);      // it was a flicker
    assert(w.step(false, true, false) == WakeWatch::Nothing);
    assert(w.step(false, false, false) == WakeWatch::Lid);

    // Opened again before the cores were off.
    w.begin(true, true);
    w.step(false, false, false);
    assert(w.step(false, false, false) == WakeWatch::Lid);

    // From the Apple menu with the lid open: stays asleep, and a key wakes.
    w.begin(true, false);
    for (int i = 0; i < 1000; ++i) assert(w.step(false, false, false) == WakeWatch::Nothing);
    assert(w.step(false, true, false) == WakeWatch::Key);

    // Then closed while asleep.
    w.begin(true, false);
    w.step(false, false, false);
    assert(w.step(true, true, false) == WakeWatch::Nothing);
    w.step(false, false, false);
    assert(w.step(false, false, false) == WakeWatch::Lid);

    // A lid sensor that is not believed cannot keep the keyboard from waking.
    w.begin(false, true);
    assert(w.step(true, false, false) == WakeWatch::Nothing);
    assert(w.step(true, true, false) == WakeWatch::Key);

    // The touch that chose Sleep still waits: it never wakes, and a key does.
    w.begin(true, false);
    for (int i = 0; i < 1000; ++i) assert(w.step(false, false, true) == WakeWatch::Nothing);
    assert(w.step(false, true, true) == WakeWatch::Key);

    // A touch counts after a second of quiet, in which every touch starts it again, and never while the lid is closed.
    w.begin(true, false);
    for (int i = 0; i < 9; ++i) assert(w.step(false, false, false) == WakeWatch::Nothing);
    assert(w.step(false, false, true) == WakeWatch::Nothing);
    for (int i = 0; i < 10; ++i) assert(w.step(false, false, false) == WakeWatch::Nothing);
    assert(w.step(true, false, true) == WakeWatch::Nothing);
    w.begin(true, false);
    for (int i = 0; i < 10; ++i) assert(w.step(false, false, false) == WakeWatch::Nothing);
    assert(w.step(false, false, true) == WakeWatch::Touch);

    // A USB mouse wakes at once with the lid open, and not with it closed.
    w.begin(true, false);
    assert(w.step(false, false, false, false) == WakeWatch::Nothing);
    assert(w.step(false, false, false, true) == WakeWatch::Usb);
    w.begin(true, true);
    for (int i = 0; i < 1000; ++i) assert(w.step(true, false, false, true) == WakeWatch::Nothing);
    assert(w.step(false, false, false, true) == WakeWatch::Nothing);
    assert(w.step(false, false, false, true) == WakeWatch::Lid);

    // The power button wakes at once with the lid open, and not with it closed.
    w.begin(true, false);
    assert(w.step(false, false, false, false, true) == WakeWatch::Button);
    w.begin(true, true);
    for (int i = 0; i < 1000; ++i) assert(w.step(true, false, false, false, true) == WakeWatch::Nothing);

    // The emulator's timer.
    WakeWatch t;
    t.limit = 50;
    for (int round = 0; round < 2; ++round) {
        t.begin(false, false);
        for (int i = 1; i < 50; ++i) assert(t.step(false, false, false) == WakeWatch::Nothing);
        assert(t.step(false, false, false) == WakeWatch::Timer);
    }
}

static void clock()
{
    WallClock c;
    uint64_t s = 7;
    const uint64_t hz = 19200000;
    assert(!c.seconds(1, hz, &s) && s == 7);                // no time yet
    c.microseconds = 1798000000ull * 1000000 + 250000;
    c.counter = 5 * hz;
    assert(c.seconds(5 * hz, hz, &s) && s == 1798000001);   // never before macOS's own time
    assert(c.seconds(5 * hz + 60 * hz, hz, &s) && s == 1798000061);
    assert(c.seconds(5 * hz + 30ull * 86400 * hz, hz, &s) && s == 1798000001 + 30 * 86400);
    assert(!c.seconds(4 * hz, hz, &s) && !c.seconds(6 * hz, 0, &s));
}

// The arbiter as spmi-pmic-arb.c has it for version 7. It knows one answer for each place, and no write but the observer's read command.
struct Arbiter {
    uint32_t version = 0x70000000, map[16] = {}, owner[16] = {}, state = 1;
    uint8_t key = 0;
    int asked = -1, reads = 0, waits = 0;
    uint32_t read(uint32_t at) {
        if (at == 0x0c400000) return version;
        if (at == 0x0c400004) return 0xabcd0000 | 16;
        if (at >= 0x0c402000 && at < 0x0c402040) return map[(at - 0x0c402000) / 4];
        if (at >= 0x0c42d000 && at < 0x0c42d040) return owner[(at - 0x0c42d000) / 4];
        assert(at >= 0x0c440000 && at < 0x0c440200 && int((at - 0x0c440000) / 0x20) == asked);
        if ((at & 0x1f) == 8) return waits-- > 0 ? 0 : state;
        assert((at & 0x1f) == 0x18);
        return 0xffffff00 | key;
    }
    void write(uint32_t at, uint32_t value) {
        assert(at >= 0x0c440000 && at < 0x0c440200 && !(at & 0x1f) && value == (1u << 27 | 0x10 << 4));
        asked = int((at - 0x0c440000) / 0x20);
        ++reads;
    }
    void delay(uint32_t) {}
};

static void button()
{
    Arbiter a;
    a14::PowerKey key(a);
    assert(key.status() == -1 && !a.reads);
    assert(!key.find());                                    // nobody has the peripheral
    a.map[2] = 0x113 << 8;                                  // the same peripheral of another device
    a.map[5] = 0x80000042 | 0x013 << 8;
    a.owner[5] = 3;
    assert(key.find() && key.place == 5);                   // somebody else's, but it can be read
    a.map[9] = 0x013 << 8;
    a.owner[9] = 0x18;
    assert(key.find() && key.place == 9);
    a.key = 0x80;
    a.waits = 50;
    assert(key.status() == 0x80 && a.asked == 9);
    a.waits = 1000;
    assert(key.status() == -1);
    a.waits = 0;
    a.state = 3;                                            // failed or denied
    assert(key.status() == -1);
    a.version = 0x50000000;
    assert(!key.find() && key.status() == -1);

    using a14::PowerPress;
    PowerPress p;
    uint64_t t = 100000;
    const auto hold = [&](uint64_t ms, bool dark = false) {
        t += 50;
        for (const uint64_t end = t + ms; t < end; t += 50) assert(p.step(true, t, dark) == PowerPress::None);
        const auto action = p.step(false, t, dark);
        return action;
    };
    // Down from the start, for ever or for a while: nothing.
    p.pause(t);
    assert(hold(10000) == PowerPress::None);
    // A press is told once, when the key goes up.
    assert(hold(150) == PowerPress::Sleep && p.held == 150);
    assert(p.step(false, t += 50, false) == PowerPress::None);
    // An impatient second press does nothing, nor does one that began within the pause.
    assert(hold(150) == PowerPress::None);
    assert(hold(3000) == PowerPress::None);
    p.pause(t);                                             // the sleep is over
    t += 3050;
    p.step(false, t, false);
    // One reading alone is no press.
    assert(p.step(true, t += 50, false) == PowerPress::None && p.unsure());
    assert(p.step(false, t += 15, false) == PowerPress::None && !p.unsure());
    // A long hold does nothing.
    assert(hold(2500) == PowerPress::None);
    // With the screen off a press turns it on, and the next one is for sleep.
    assert(hold(200, true) == PowerPress::Light);
    assert(hold(200) == PowerPress::Sleep);

    // Asleep: the key wakes once it has been up. The press that wakes does not send the laptop to sleep again.
    p.asleep();
    assert(!p.wished);
    for (int i = 0; i < 100; ++i) assert(!p.wakes(true));
    assert(!p.wakes(false) && p.wakes(true));
    t += 1000000;
    p.pause(t);
    assert(hold(700) == PowerPress::None);
    t += 5000;
    p.step(false, t, false);
    assert(hold(100) == PowerPress::Sleep);

    // On the way to a sleep: the bounce of the first press is nothing, a press after it ends the sleep at once, and does nothing else.
    assert(p.going && hold(100) == PowerPress::None && !p.wished);
    t += 1000;
    p.step(false, t, true);
    assert(hold(100, true) == PowerPress::None && p.wished);
    p.goes(t);                                              // macOS says so later, which changes nothing
    p.asleep();
    assert(p.wished && p.wakes(false));
    p.pause(t);                                             // the sleep is over
    assert(!p.wished && !p.going && !p.wakes(false));
    // A sleep from the menu, with the key seen up before it: the first look may already see a new press.
    t += 5000;
    p.step(false, t, false);
    p.goes(t);
    assert(!p.armed);
    t += 1000;
    p.step(false, t, false);
    p.asleep();
    assert(p.wakes(true));
    // macOS did not sleep after all: the screen comes back if somebody asked for it, and at the latest after a minute.
    assert(p.stays(t) == PowerPress::None && p.stays(t) == PowerPress::None);
    t += 5000;
    p.step(false, t, false);
    p.goes(t);
    t += 1000;
    p.step(false, t, false);
    assert(hold(100) == PowerPress::None && p.wished && p.stays(t) == PowerPress::Light && !p.going);
    t += 5000;
    p.step(false, t, false);
    p.goes(t);
    t += 1000;
    p.step(false, t, false);
    assert(hold(100) == PowerPress::None && p.step(false, t + 61000, false) == PowerPress::Light && !p.going);

    // The screen after the button: taps until a picture is shown.
    using a14::ScreenOn;
    ScreenOn on;
    assert(on.step(5, 7) == ScreenOn::None);
    on.begin(1000);
    assert(on.step(1200, 8) == ScreenOn::None && on.step(1300, 9) == ScreenOn::Tap && on.step(1350, 9) == ScreenOn::None);
    assert(on.step(2299, 9) == ScreenOn::None && on.step(2300, 9) == ScreenOn::Tap && on.step(2350, 10) == ScreenOn::Shown && !on.on && on.taps == 2);
    on.begin(5000);
    uint32_t taps = 0;
    ScreenOn::News news = ScreenOn::None;
    for (uint64_t at = 5000; at < 20000 && news != ScreenOn::Failed; at += 50) taps += (news = on.step(at, 10)) == ScreenOn::Tap;
    assert(taps == 4 && news == ScreenOn::Failed && !on.on);

    // The tap itself: down, up, once for each time it is asked for, and never over a key that somebody holds.
    a14::ShiftTap shift;
    int sent = 0;
    uint8_t modifiers = 0;
    const auto send = [&](const uint8_t *r, uint32_t n) {
        assert(n == 9 && r[0] == 2);
        for (int i = 2; i < 9; ++i) assert(!r[i]);
        modifiers = r[1];
        ++sent;
    };
    shift.step(0, false, 0, send);
    assert(!sent);
    shift.step(1, false, 1000, send);
    assert(sent == 1 && modifiers == 2);
    shift.step(1, false, 40000, send);
    assert(sent == 1);
    shift.step(1, false, 41000, send);
    assert(sent == 2 && !modifiers);
    shift.step(1, false, 90000, send);
    shift.step(2, true, 91000, send);
    shift.step(2, false, 92000, send);
    assert(sent == 2);
    shift.step(3, false, 93000, send);
    shift.reported();
    shift.step(3, false, 200000, send);
    assert(sent == 3);

    // Black screens and pictures.
    a14::Darkness d;
    assert(!d.step(0, 1) && !d.step(0, 5) && d.step(1, 5) && d.step(1, 5) && !d.step(1, 6));
    assert(d.step(2, 7) && !d.step(2, 8) && !d.step(2, 8));
}

int main()
{
    button();
    lid();
    wake();
    clock();
    puts("a14-sleep: PASS");
}
