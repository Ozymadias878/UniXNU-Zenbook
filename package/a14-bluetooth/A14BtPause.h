// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stops the searches for other devices while a new LE link is young. macOS searches without a break while its Bluetooth settings are open, and in
// a14-usb-41 each of 50 new links to a keyboard died in such a search before the first packet of the keyboard (reason 3e). Linux ends its searches
// before it connects. Here the link's first event stops them: the classic search (Inquiry) and the LE scan. macOS is told what it expects,
// so for it an Inquiry only finds nothing for a while. In a14-usb-43 links died with the searches stopped, too, so these are not the only cause.
//
// The whole packets that it needs also pass A14BtConnect.h, which changes how links are opened.
//
// This sits between macOS and QcaBluetooth, in both directions of the H4 stream. Side supplies:
//   size_t mac(const uint8_t *, size_t)      gives bytes to macOS, answers how many it took
//   void chip(const uint8_t *, size_t)       sends bytes to the chip; the caller keeps kRoom free beside what it passes to fromMac
//   void paused(bool classic, bool scan)     for the log
//   void opening(unsigned plan)              for the log
#pragma once
#include "A14BtConnect.h"
#include <stddef.h>
#include <stdint.h>

namespace a14 {

template <class Side> class BtPause {
public:
    static constexpr uint64_t kPause = 30000000000ull;      // ns after the link came up; typing a passkey fits in
    static constexpr size_t kRoom = 64;

    explicit BtPause(Side side) : side_(side) {}

    __attribute__((minsize)) void reset()
    {
        mac_ = Way{};
        chip_ = Way{};
        connect_.reset();
        given_ = size_ = whole_ = 0;
        until_ = inquiryEnd_ = 0;
        free_ = true;
        inquiry_ = quiet_ = scan_ = scanOff_ = stopInquiry_ = stopScan_ = false;
        dropCancel_ = dropScan_ = ended_ = oweStatus_ = oweCancel_ = false;
    }

    // An answer to a command of its own is on the way. Until then the caller takes nothing from macOS, which knows nothing of that command.
    bool busy() const { return dropCancel_ || dropScan_; }

    __attribute__((minsize)) void fromMac(const uint8_t *p, size_t n, uint64_t now)
    {
        for (size_t i = 0; i < n;) {
            if (mac_.left) {
                const size_t take = n - i < mac_.left ? n - i : mac_.left;
                side_.chip(p + i, take);
                mac_.left -= uint32_t(take);
                i += take;
                continue;
            }
            mac_.data[mac_.have++] = p[i++];
            const uint8_t type = mac_.data[0];
            if (type < 1 || type > 5 || type == 4) {        // QcaBluetooth objects to it
                side_.chip(mac_.data, 1);
                mac_.have = 0;
                continue;
            }
            const unsigned header = type == 1 || type == 3 ? 4 : 5;
            if (mac_.have < header) continue;
            const uint32_t body = type == 1 || type == 3 ? mac_.data[3] : u16(mac_.data + 3) & (type == 5 ? 0x3fff : 0xffff);
            const uint16_t op = type == 1 ? u16(mac_.data + 1) : 0;
            const bool mine = (op == kInquiry && body == 5) || (op == kInquiryCancel && !body) || (op == kScanEnable && body == 6);
            const bool link = type == 1 && BtConnect::wants(op, body);
            if ((mine || link) && mac_.have < header + body) continue;
            const size_t have = mac_.have;
            mac_.have = 0;
            if (mine) {
                command(op, now);
                continue;
            }
            if (type == 1 && op != kCompletedPackets) free_ = false;
            if (link) {
                if (connect_.fromMac(mac_.data)) side_.opening(connect_.plan());
                side_.chip(mac_.data, 4u + mac_.data[3]);
                continue;
            }
            side_.chip(mac_.data, have);
            mac_.left = body;
        }
    }

    // Answers how many of the bytes were taken. The rest comes again. macOS gets each packet in one piece: when bluetoothd has read half a packet
    // and then keeps itself busy for half a second, it takes the rest for lost and resets the chip, with all links.
    __attribute__((minsize)) size_t fromChip(const uint8_t *p, size_t n, uint64_t now)
    {
        size_t i = 0;
        while (deliver() && i < n) {
            if (chip_.left) {
                size_t take = n - i < chip_.left ? n - i : chip_.left;
                if (whole_) {
                    for (size_t k = 0; k < take; ++k) out_[whole_++] = p[i + k];
                    chip_.left -= uint32_t(take);
                    i += take;
                    if (!chip_.left) {
                        size_ = whole_;
                        given_ = whole_ = 0;
                    }
                    continue;
                }
                take = side_.mac(p + i, take);
                if (!take) break;
                chip_.left -= uint32_t(take);
                i += take;
                continue;
            }
            chip_.data[chip_.have++] = p[i++];
            const uint8_t type = chip_.data[0];
            const unsigned header = type == 4 ? 3 : type == 3 ? 4 : 5;
            if (type < 2 || type > 5) {
                put(chip_.data, 1);
                chip_.have = 0;
                continue;
            }
            if (chip_.have < header) continue;
            if (type == 4) {
                if (chip_.have < header + chip_.data[2]) continue;
                const size_t have = chip_.have;
                chip_.have = 0;
                connect_.fromChip(chip_.data + 1);
                if (event(chip_.data + 1, now)) put(chip_.data, have);
                continue;
            }
            chip_.left = type == 3 ? chip_.data[3] : u16(chip_.data + 3) & (type == 5 ? 0x3fff : 0xffff);
            chip_.have = 0;
            put(chip_.data, header);
            if (chip_.left && header + chip_.left <= sizeof out_) {
                whole_ = header;
                size_ = 0;
            }
        }
        return i;
    }

    // To be called whenever the thread looks: ends the pause, stops the searches, and gives macOS what it has not taken yet.
    __attribute__((minsize)) void step(uint64_t now)
    {
        if (!deliver() || chip_.have || chip_.left) return;
        if (oweStatus_) {
            const uint8_t status[] = {4, 0x0f, 4, 0, 1, kInquiry & 0xff, kInquiry >> 8};
            oweStatus_ = false;
            put(status, sizeof status);
        } else if (oweCancel_) {
            const uint8_t complete[] = {4, 0x0e, 4, 1, kInquiryCancel & 0xff, kInquiryCancel >> 8, 0};
            oweCancel_ = false;
            put(complete, sizeof complete);
        } else if (quiet_ && !dropCancel_ && now >= inquiryEnd_) {
            const uint8_t complete[] = {4, 0x01, 1, 0};
            quiet_ = false;
            put(complete, sizeof complete);
        }
        (void)deliver();
        // A command of its own goes out only between macOS's, and when the chip has answered the last one.
        if (!free_ || mac_.have || mac_.left) return;
        if (stopInquiry_) {
            stopInquiry_ = false;
            if (!inquiry_) return;
            const uint8_t cancel[] = {1, kInquiryCancel & 0xff, kInquiryCancel >> 8, 0};
            side_.chip(cancel, sizeof cancel);
            inquiry_ = free_ = false;
            quiet_ = dropCancel_ = true;
            ended_ = false;
        } else if (stopScan_) {
            stopScan_ = false;
            if (scan_ && !scanOff_) sendScan(false);
        } else if (scanOff_ && now >= until_) {
            if (scan_) sendScan(true);
            else scanOff_ = false;
        }
    }

    // When step() has something to do without a new byte.
    uint64_t deadline() const
    {
        uint64_t at = UINT64_MAX;
        // Then a byte, or macOS taking some, wakes the thread.
        if (given_ < size_ || chip_.have || chip_.left) return at;
        if (oweStatus_ || oweCancel_) return 0;
        if (quiet_ && !dropCancel_) at = inquiryEnd_;
        if (scanOff_ && free_ && !mac_.have && !mac_.left && until_ < at) at = until_;
        return at;
    }

private:
    static constexpr uint16_t kInquiry = 0x0401, kInquiryCancel = 0x0402, kCompletedPackets = 0x0c35, kScanEnable = 0x2042;
    struct Way { uint32_t left = 0, have = 0; uint8_t data[264] = {}; };

    static uint16_t u16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }

    void sendScan(bool on)
    {
        const uint8_t off[sizeof scanCommand_] = {1, kScanEnable & 0xff, kScanEnable >> 8, 6};
        side_.chip(on ? scanCommand_ : off, sizeof off);
        scanOff_ = !on;
        free_ = false;
        dropScan_ = true;
    }

    // One of macOS's commands about a search, whole.
    __attribute__((minsize)) void command(uint16_t op, uint64_t now)
    {
        uint8_t *c = mac_.data;
        if (op == kInquiry) {
            inquiryEnd_ = now + c[7] * 1280000000ull;
            if (now < until_ || quiet_) {
                quiet_ = oweStatus_ = true;
                return;
            }
            inquiry_ = true;
        } else if (op == kInquiryCancel) {
            if (quiet_) {
                quiet_ = false;
                oweCancel_ = true;
                return;
            }
        } else {
            for (unsigned i = 0; i < sizeof scanCommand_; ++i) scanCommand_[i] = c[i];
            scan_ = c[4] & 1;
            scanOff_ = scan_ && now < until_;
            if (scanOff_) for (unsigned i = 4; i < sizeof scanCommand_; ++i) c[i] = 0;
        }
        free_ = false;
        side_.chip(c, 4u + c[3]);
    }

    // Answers whether macOS gets to see it.
    __attribute__((minsize)) bool event(const uint8_t *e, uint64_t now)
    {
        const uint8_t code = e[0], size = e[1];
        if (code == 0x01) {
            inquiry_ = quiet_ = false;
            ended_ = true;
        } else if (code == 0x0f && size >= 4) {
            if (e[3]) free_ = true;
            if (u16(e + 4) == kInquiry && e[2]) inquiry_ = false;
        } else if (code == 0x0e && size >= 4) {
            if (e[2]) free_ = true;
            const uint16_t op = u16(e + 3);
            if (op == kInquiryCancel) {
                if (dropCancel_) {
                    dropCancel_ = false;
                    // Refused, and not because the search had just ended: it goes on, and the chip says when it ends.
                    if (e[5] && !ended_) {
                        quiet_ = false;
                        inquiry_ = true;
                    }
                    return false;
                }
                if (!e[5]) inquiry_ = false;
            } else if (op == kScanEnable && dropScan_) return dropScan_ = false;
        } else if (code == 0x3e && size >= 6 && (e[2] == 0x01 || e[2] == 0x0a || e[2] == 0x29) && !e[3] && !e[6]) {
            // A link that this side started.
            until_ = now + kPause;
            stopInquiry_ = inquiry_;
            stopScan_ = scan_ && !scanOff_;
            if (stopInquiry_ || stopScan_) side_.paused(stopInquiry_, stopScan_);
        }
        return true;
    }

    // For macOS. Only called when everything before was taken.
    void put(const uint8_t *p, size_t n)
    {
        for (size_t i = 0; i < n; ++i) out_[i] = p[i];
        size_ = n;
        given_ = 0;
    }
    bool deliver()
    {
        if (given_ < size_) given_ += side_.mac(out_ + given_, size_ - given_);
        return given_ >= size_;
    }

    Side side_;
    BtConnect connect_;
    Way mac_, chip_;
    uint8_t out_[2048] = {}, scanCommand_[10] = {};       // the chip's data packets have up to 1026 bytes
    size_t given_ = 0, size_ = 0, whole_ = 0;       // whole_: bytes of a packet that is not whole yet
    uint64_t until_ = 0, inquiryEnd_ = 0;
    bool free_ = true;                              // the chip takes another command
    bool inquiry_ = false, quiet_ = false;          // a search runs; macOS believes that one runs
    bool scan_ = false, scanOff_ = false;           // macOS wants the scan; it is off all the same
    bool stopInquiry_ = false, stopScan_ = false;
    bool dropCancel_ = false, dropScan_ = false;    // the answer to a command of its own
    bool ended_ = false;                            // the search ended while its cancel was on the way
    bool oweStatus_ = false, oweCancel_ = false;
};

} // namespace a14
