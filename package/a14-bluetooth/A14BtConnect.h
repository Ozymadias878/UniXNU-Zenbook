// SPDX-License-Identifier: BSD-2-Clause-Patent
// Makes macOS connect LE devices the way Linux does, by changes to a few packets between macOS and the chip:
// - The chip's 2M radio mode is hidden. With it macOS makes 2M the only preferred mode and opens each link for 1M and 2M; Linux uses 1M. (UniXNU's
//   QcaBluetooth, pull request 5: with 2M hidden a BLE keyboard worked on another device with this macOS.)
// - "Write LE Host Support" gets a 0 as its second value, which newer specifications demand. The chip refuses macOS's 1, and the setting is lost.
// - When links die before the first packet (reason 3e), the next ones are opened with other values, two links for each plan. A plan that works stays.
// The numbers are those of the Bluetooth Core Specification, volume 4 part E.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace a14 {

class BtConnect {
public:
    // 0 macOS's values; 1 Linux's; 2 also the device's address instead of the accept list; 3 also a random address of its own.
    static constexpr unsigned kPlans = 4;
    unsigned plan() const { return lost_ / 2 % kPlans; }
    void reset() { listed_ = 0; }                   // the chip starts anew

    static bool wants(uint16_t op, uint32_t body)
    {
        return (op == kHostSupport && body == 2) || (op == kCreate && (body == 26 || body == 42 || body == 58)) || (op == kListAdd && body == 7) ||
               (op == kListRemove && body == 7) || (op == kListClear && !body);
    }

    // A whole command of macOS with its H4 type. Answers whether it opens a link.
    __attribute__((minsize)) bool fromMac(uint8_t *c)
    {
        const uint16_t op = uint16_t(c[1] | c[2] << 8);
        if (op == kHostSupport) c[5] = 0;
        else if (op == kListClear) listed_ = 0;
        else if (op == kListRemove) listed_ -= listed_ != 0;
        else if (op == kListAdd) {
            ++listed_;
            for (unsigned i = 0; i < sizeof device_; ++i) device_[i] = c[4 + i];
        } else if (op == kCreate && (c[13] & 1)) {
            // The values for 1M come first.
            c[3] = 26;
            c[13] = 1;
            const unsigned now = plan();
            if (now >= 1) {
                static constexpr uint8_t kLinux[] = {0x60, 0, 0x60, 0, 0x18, 0, 0x28, 0, 0, 0, 0x2a, 0, 0, 0, 0, 0};
                for (unsigned i = 0; i < sizeof kLinux; ++i) c[14 + i] = kLinux[i];
            }
            if (now >= 2 && c[4] == 1 && listed_ == 1) {
                c[4] = 0;
                for (unsigned i = 0; i < sizeof device_; ++i) c[6 + i] = device_[i];
            }
            if (now >= 3) c[5] |= 1;
            return true;
        }
        return false;
    }

    // A whole event of the chip, without its H4 type.
    __attribute__((minsize)) void fromChip(uint8_t *e)
    {
        const uint8_t code = e[0], size = e[1];
        if (code == 0x0e && size >= 12 && e[3] == (kFeatures & 0xff) && e[4] == kFeatures >> 8 && !e[5]) e[7] &= 0xfe;
        else if (code == 0x05 && size >= 4 && !e[2] && e[5] == 0x3e) ++lost_;
    }

private:
    static constexpr uint16_t kHostSupport = 0x0c6d, kFeatures = 0x2003, kListClear = 0x2010, kListAdd = 0x2011, kListRemove = 0x2012, kCreate = 0x2043;
    uint32_t lost_ = 0, listed_ = 0;
    uint8_t device_[7] = {};                        // the type and address that were last put on the accept list
};

} // namespace a14
