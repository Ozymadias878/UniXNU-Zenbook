// c++ -std=c++20 -Wall -Wextra -Werror -I package/a14-wifi tests/a14-wifi-available.cpp -o /tmp/t && /tmp/t
#include "WifiAvailable.h"
#include <cassert>
#include <cstdio>

using W = WifiAvailable;

int main() {
  { // nobody answers: four messages, en0 announced with the first two only
    W w; unsigned said[8] = {}, n = 0, announced = 0;
    for (unsigned s = 1; s < 500; ++s) if (w.second(s, 0, false, false)) { said[n++] = s; announced += w.announce(); }
    assert(n == 4 && said[0] == 4 && said[1] == 16 && said[2] == 41 && said[3] == 101 && announced == 2 && w.over); }
  { // a search or a join starts the wait again; without a link the message still comes
    W w; for (unsigned s = 1; s < 10; ++s) assert(!w.second(s, s, false, false));
    for (unsigned s = 10; s < 20; ++s) assert(!w.second(s, 9, false, true));
    for (unsigned s = 20; s < 23; ++s) assert(!w.second(s, 9, false, false));
    assert(w.second(23, 9, false, false) && w.announce()); }
  { // never again after a link
    W w; assert(w.second(4, 0, false, false)); assert(!w.second(6, 1, false, true)); assert(!w.second(8, 1, true, true) && w.over);
    for (unsigned s = 9; s < 300; ++s) assert(!w.second(s, 1, false, false)); }
  { // a radio that is switched on late still gets its message
    W w; for (unsigned s = 1; s < 60; ++s) assert(!w.second(s, 0, false, true));
    assert(!w.second(62, 0, false, false)); assert(w.second(63, 0, false, false)); }
  { // after a wake the same, without an announcement
    W w; w.second(4, 0, false, false); w.second(20, 1, true, true); assert(w.over);
    w.woke(1000, 1); unsigned said[8] = {}, n = 0;
    for (unsigned s = 1000; s < 1500; ++s) if (w.second(s, 1, false, false)) { assert(!w.announce()); said[n++] = s; }
    assert(n == 4 && said[0] == 1004 && said[1] == 1016 && said[2] == 1041 && said[3] == 1101 && w.over);
    w.woke(2000, 1); assert(w.second(2004, 1, false, false)); assert(!w.second(2010, 1, true, true) && w.over); }
  { // switched off: nothing, a wake included
    W w; w.off = true; w.woke(10, 0); for (unsigned s = 10; s < 300; ++s) assert(!w.second(s, 0, false, false)); }
  puts("PASS a14-wifi-available");
}
