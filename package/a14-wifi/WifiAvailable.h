// When to tell macOS that the Wi-Fi driver is there and available, so that it joins its saved networks after a start and after a wake.
//
// airportd makes a record of an interface when it starts and when the interface is attached, and asks the driver for that. The A14's
// en0 is there long before the radio (17 s and 39 s), so airportd's only try failed ("BSD driver init failed for en0", a14-usb-54) and
// it had no record of en0 until the next start. Without one it hears no event of the driver: no join after a start, none after a
// lost link, none after a wake. So once the radio is there, en0 is announced as attached again; configd, which has it in its list
// already, leaves it at that.
//
// With a record, airportd starts a search when the driver becomes available. It acts only on a change, and a new record counts as
// available: every message is "not available", then "available". A search is not the end of it, only a link is.
#ifndef A14_WIFI_AVAILABLE_H
#define A14_WIFI_AVAILABLE_H

#include <stdint.h>

// APPLE80211_M_DRIVER_AVAILABLE of 26C5035r. airportd reads its report only when it has this size.
struct driver_available_event {
  uint32_t version, flags, available, number, reason, sub_reason, minor_reason;
  char reason_text[100];
  uint8_t rest[120];
};
static_assert(sizeof(driver_available_event) == 248 && __builtin_offsetof(driver_available_event, available) == 8 &&
              __builtin_offsetof(driver_available_event, reason) == 16 && __builtin_offsetof(driver_available_event, reason_text) == 28,
              "26C5035r driver available event");
enum { kEvDriverAvailable = 55 };
enum : uint32_t { kDriverInitializing = 0xe0821803u };   // the reason for which airportd files no report of a fault

struct WifiAvailable {
  static constexpr unsigned kTimes = 4;
  unsigned told = 0;
  uint32_t searches = 0;   // macOS's own, at the last look
  bool over = false, off = false, wake = false;
  unsigned from = 0;       // the second of the start or the wake, or of the last search

  // The radio is back after a sleep and macOS was told that the link is gone.
  void woke(unsigned second, uint32_t searchesNow) {
    if (off) return;
    over = false; wake = true; told = 0; from = second; searches = searchesNow;
  }

  // en0 is announced before the first two messages after a start; the second time in case the first was not heard.
  bool announce() const { return !wake && told <= 2; }

  // Once a second: is it time for a message? busy: a join, a link, or a radio that is off. These and a search start the wait again.
  bool second(unsigned now, uint32_t searchesNow, bool joined, bool busy) {
    constexpr unsigned quiet[kTimes] = { 4, 12, 25, 60 };
    if (over || off) return false;
    if (joined || told == kTimes) { over = true; return false; }
    if (busy || searchesNow != searches) { searches = searchesNow; from = now; return false; }
    if (now - from < quiet[told]) return false;
    from = now; ++told;
    return true;
  }
};

#endif
