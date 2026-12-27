// SPDX-License-Identifier: BSD-2-Clause-Patent
// g++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined tests/a14-sleep.cpp && ./a.out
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

int main()
{
    lid();
    wake();
    clock();
    puts("a14-sleep: PASS");
}
