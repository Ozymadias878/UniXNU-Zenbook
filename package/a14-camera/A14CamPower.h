// SPDX-License-Identifier: GPL-2.0-only
// The colour camera's power, and its light. The order is Linux ov02c10.c's: clock, supplies, then the reset line.
//
// The white light next to the lens is a pin that only software moves; nothing in the laptop ties it to the sensor. So this is the one place
// that gives the sensor power, and it holds to this: the light is on, and seen to be on, before the sensor gets its clock, a supply or its
// reset line, and it goes off only after all of them are off. If the light cannot be seen to be on, the sensor stays off. Nothing else in
// the tree may switch these supplies, this clock or these pins.
//
// Board supplies: light(on), lightIsOn(), supply(which, on) for which = 0 (1.8 V, I/O) and 1 (2.8 V, analogue and core), clock(on),
// reset(held), and sleep(ms). supply and clock answer whether it worked.
#pragma once
#include <stdint.h>

namespace a14 {

template <class Board> struct CamPower {
    Board &board;
    bool powered = false;

    // Answers 0, or the number of the step that failed, after which everything is off again.
    int on() {
        if (powered) return 0;
        board.light(true);
        board.sleep(1);
        if (!board.lightIsOn()) { off(); return 1; }
        powered = true;                     // from here on off() has work to do
        board.reset(true);
        if (!board.clock(true)) { off(); return 2; }
        if (!board.supply(0, true)) { off(); return 3; }
        if (!board.supply(1, true)) { off(); return 4; }
        board.sleep(3);                     // the reset line is held for at least 2 ms
        board.reset(false);
        board.sleep(6);                     // and the sensor answers 5 ms after it
        return 0;
    }
    // Always goes through every step, so that a half-finished on() ends here as well. The light is last.
    void off() {
        board.reset(true);
        (void)board.supply(1, false);
        (void)board.supply(0, false);
        (void)board.clock(false);
        board.sleep(2);
        powered = false;
        board.light(false);
    }
};

}  // namespace a14
