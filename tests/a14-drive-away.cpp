// SPDX-License-Identifier: MIT
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined tests/a14-drive-away.cpp && ./a.out
#define A14_USB_SMALL
#include "../package/yoga-usb/A14DriveAway.h"
#include <cassert>
#include <cstdio>

// A drive that is gone between two times, each time `gaps` says so. Restarting the controller takes 300 ms, and 10 s when nothing is there.
struct Drive {
    uint64_t gaps[2][2];
    uint64_t clock = 0;
    uint32_t count = 0;
    bool lost = true;
    uint64_t now() const { return clock; }
    void sleep(uint32_t ms) { clock += ms; }
    uint32_t restarts() const { return count; }
    bool gone() const { return (clock >= gaps[0][0] && clock < gaps[0][1]) || (clock >= gaps[1][0] && clock < gaps[1][1]); }
    bool read() {
        if (gone()) lost = true;
        if (lost) {
            ++count;
            for (unsigned ms = 0; gone(); ms += 100) {
                if (ms >= 10000) return false;
                clock += 100;
            }
            clock += 300;
            lost = gone();
        }
        ++clock;
        return !lost;
    }
};

int main()
{
    uint32_t steady = 0;
    Drive never{{{0, 0}, {0, 0}}}, late{{{1500, 6000}, {0, 0}}}, twice{{{200, 2000}, {3000, 7000}}}, already{{{0, 2000}, {5000, 9000}}}, slow{{{0, 25000}, {0, 0}}}, gone{{{1000, ~0ull}, {0, 0}}};
    assert(a14DriveIsBack(never, steady) && never.clock < 5000);
    assert(a14DriveIsBack(late, steady) && late.clock >= 7500 && late.clock < 8500 && steady >= 6000 && steady < 7000);        // not before the drop, although it answered until then
    assert(a14DriveIsBack(twice, steady) && twice.clock >= 8500 && twice.clock < 9500);
    assert(a14DriveIsBack(already, steady) && already.clock >= 10500 && already.clock < 11500);     // away at the first look: that was not the drop
    assert(a14DriveIsBack(slow, steady) && slow.clock < 31000);
    assert(!a14DriveIsBack(gone, steady) && gone.clock < 45000);
    std::puts("a14-drive-away: PASS");
}
