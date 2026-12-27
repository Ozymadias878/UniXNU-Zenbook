// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-top-row.cpp && ./a.out
#include "A14TopRow.h"
#include <cstdio>
#include <string>
#include <vector>

// Each line: what the keyboard sends, and all that macOS gets for it, in hex; the letters' spare byte is left out.
static a14::TopRow row;
static int wrong;
static std::string hex(const uint8_t *b, uint32_t n)
{
    std::string s;
    for (uint32_t i = 0; i < n; ++i) { char t[4]; std::snprintf(t, sizeof t, "%02x", b[i]); s += t; }
    return s;
}
static void key(int line, std::vector<uint8_t> in, const std::string &want)
{
    std::string got;
    row.take(in.data(), uint32_t(in.size()), [&](const uint8_t *b, uint32_t n) { got += (got.empty() ? "" : " ") + hex(b, n); });
    if (got != want) { ++wrong; std::printf("line %d: %s, not %s\n", line, got.c_str(), want.c_str()); }
}
static void light(int line, uint32_t want)
{
    if (row.lightPresses != want) { ++wrong; std::printf("line %d: %u presses of the light's key, not %u\n", line, row.lightPresses, want); }
}
#define LIGHT(want) light(__LINE__, want)
#define KEY(want, ...) key(__LINE__, {__VA_ARGS__}, want)

int main()
{
    // Plain letters pass, with their modifiers.
    KEY("020200040000000000", 2, 2, 0, 4, 0, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    // F6 alone is brighter, F1 mute, F2 quieter, F3 louder, F5 darker, also next to a letter that stays down.
    KEY("020000000000000000 036f00", 2, 0, 0, 0x3f, 0, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0x3f, 0, 0, 0, 0, 0);
    KEY("020000000000000000 030000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    KEY("020000040000000000 03e200", 2, 0, 0, 4, 0x3a, 0, 0, 0, 0);
    KEY("020000040000000000 03ea00", 2, 0, 0, 4, 0x3b, 0, 0, 0, 0);
    KEY("020000040000000000 03e900", 2, 0, 0, 4, 0x3c, 0, 0, 0, 0);
    KEY("020000040000000000 037000", 2, 0, 0, 4, 0x3e, 0, 0, 0, 0);
    KEY("020000000000000000 030000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    // F4 and F7 to F12 stay what they are.
    KEY("0200003d4500000000", 2, 0, 0, 0x3d, 0x45, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    // With fn: louder becomes F3, brighter F6, and shift stays.
    KEY("0200003c0000000000", 3, 0xe9, 0);
    KEY("020000000000000000", 3, 0, 0);
    KEY("020200000000000000", 2, 2, 0, 0, 0, 0, 0, 0, 0);
    KEY("0202003f0000000000", 0x5a, 0x20, 0, 0, 0, 0);
    KEY("020200000000000000", 0x5a, 0, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    // Other consumer keys pass.
    KEY("03cd00", 3, 0xcd, 0);
    KEY("030000", 3, 0, 0);
    KEY("033902", 3, 0x39, 2);
    KEY("030000", 3, 0, 0);
    // fn and Esc: as the keyboard has it. A key held at that moment is let go.
    KEY("0200003e0000000000", 0x5a, 0x10, 0, 0, 0, 0);
    KEY("020000000000000000", 0x5a, 0x4e, 0, 0, 0, 0);
    KEY("", 0x5a, 0, 0, 0, 0, 0);
    KEY("0200003f0000000000", 2, 0, 0, 0x3f, 0, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    KEY("036f00", 0x5a, 0x20, 0, 0, 0, 0);
    KEY("030000", 0x5a, 0, 0, 0, 0, 0);
    KEY("03e900", 3, 0xe9, 0);
    KEY("030000", 3, 0, 0);
    KEY("", 0x5a, 0x4e, 0, 0, 0, 0);
    KEY("020000000000000000 03e900", 2, 0, 0, 0x3c, 0, 0, 0, 0, 0);
    // Without a light to set, its key with fn is as unknown as before.
    KEY("", 0x5a, 0xc7, 0, 0, 0, 0);
    KEY("020000000000000000 030000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    // With one, F4 alone sets it, once each time, and macOS sees no key. With fn it is F4.
    row.light = true;
    KEY("020000040000000000", 2, 0, 0, 4, 0x3d, 0, 0, 0, 0);
    KEY("020000040005000000", 2, 0, 0, 4, 0x3d, 5, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    LIGHT(1);
    KEY("0200003d0000000000", 0x5a, 0xc7, 0, 0, 0, 0);
    KEY("020000000000000000", 0x5a, 0, 0, 0, 0, 0);
    LIGHT(1);
    // A volume key that was held is let go first.
    KEY("020000000000000000 03e900", 2, 0, 0, 0x3c, 0, 0, 0, 0, 0);
    KEY("020000000000000000 030000", 2, 0, 0, 0x3d, 0, 0, 0, 0, 0);
    KEY("020000000000000000 03e900", 2, 0, 0, 0x3c, 0, 0, 0, 0, 0);
    KEY("020000000000000000 030000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    LIGHT(2);
    // fn and Esc swap this one too.
    KEY("", 0x5a, 0x4e, 0, 0, 0, 0);
    KEY("0200003d0000000000", 2, 0, 0, 0x3d, 0, 0, 0, 0, 0);
    KEY("020000000000000000", 2, 0, 0, 0, 0, 0, 0, 0, 0);
    KEY("", 0x5a, 0xc7, 0, 0, 0, 0);
    KEY("", 0x5a, 0, 0, 0, 0, 0);
    LIGHT(3);
    // Reports of other lengths pass as they are.
    KEY("07", 7);
    if (wrong) return 1;
    std::puts("A14 top row PASS");
}
