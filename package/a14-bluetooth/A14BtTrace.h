// SPDX-License-Identifier: BSD-2-Clause-Patent
// Says in the boot log how Bluetooth connections go: which step was asked for, how it ended and why a link broke. It reads the bytes between
// macOS and the chip as they pass and changes nothing. It never says an address, a name, a key, a passkey or a value that a device
// sent, so nothing of what is typed. The numbers are those of the Bluetooth Core Specification, volume 4 part E (HCI) and volume 3 (L2CAP, ATT, SMP).
// Out supplies operator()(const char *format, ...), one call for each line.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace a14 {

template <class Out> class BtTrace {
public:
    static constexpr unsigned kMostLines = 600;     // for one start of the machine

    explicit BtTrace(Out out) : out_(out) {}
    void fromMac(const uint8_t *bytes, size_t count) { feed(mac_, bytes, count, true); }
    void fromChip(const uint8_t *bytes, size_t count) { feed(chip_, bytes, count, false); }
    // The chip starts anew.
    void reset() { mac_ = Stream{}; chip_ = Stream{}; asked_ = 0; }

private:
    // One direction of the H4 stream. The start of each packet is enough.
    struct Stream { uint8_t type = 0, have = 0; uint32_t skip = 0; uint8_t data[64] = {}; };

    static uint32_t u16(const uint8_t *p) { return p[0] | uint32_t(p[1]) << 8; }
    static unsigned headerOf(uint8_t type) { return type == 1 || type == 3 ? 3 : type == 4 ? 2 : 4; }

    __attribute__((minsize)) void feed(Stream &s, const uint8_t *p, size_t n, bool mac)
    {
        for (size_t i = 0; i < n;) {
            if (!s.type) {
                // Bytes outside a packet belong to the chip's sleep protocol, which ends below this.
                if (p[i] >= 1 && p[i] <= 5) s = Stream{p[i], 0, 0, {}};
                ++i;
                continue;
            }
            const unsigned header = headerOf(s.type);
            if (s.have < header) {
                s.data[s.have++] = p[i++];
                if (s.have < header) continue;
                s.skip = s.type == 1 || s.type == 3 ? s.data[2] : s.type == 4 ? s.data[1] : u16(s.data + 2) & (s.type == 5 ? 0x3fff : 0xffff);
            } else {
                size_t take = n - i < s.skip ? n - i : s.skip;
                for (size_t k = 0; k < take && s.have < sizeof s.data; ++k) s.data[s.have++] = p[i + k];
                i += take;
                s.skip -= uint32_t(take);
            }
            if (s.skip) continue;
            const uint8_t type = s.type;
            s.type = 0;
            if (type == 1 && mac) command(s.data, s.have);
            else if (type == 4 && !mac) event(s.data, s.have);
            else if (type == 2) data(s.data, s.have, mac);
            else if (type == 3) voice(s.data, mac);
        }
    }

    template <class... A> void line(const char *format, A... a)
    {
        if (lines_ >= kMostLines) return;
        if (++lines_ == kMostLines) out_("link: no more lines in this start");
        else if constexpr (sizeof...(a)) out_(format, a...);
        else out_("%s", format);
    }

    void target(const uint8_t *typeAndAddress)
    {
        for (unsigned i = 0; i < 7; ++i) target_[i] = typeAndAddress[i];
        seen_ = 0;
    }

    // Each command once, which shows how macOS sets the chip up. The values only of those that hold neither an address nor a key nor a name.
    __attribute__((minsize)) void first(uint32_t op, const uint8_t *p, unsigned size)
    {
        for (unsigned i = 0; i < known_; ++i) if (commands_[i] == op) return;
        if (known_ == sizeof commands_ / sizeof *commands_) return;
        commands_[known_++] = uint16_t(op);
        static constexpr uint16_t kOpen[] = {0x080f, 0x0c01, 0x0c05, 0x0c1a, 0x0c33, 0x0c45, 0x0c56, 0x0c63, 0x0c6d, 0x0c7a, 0x2001, 0x2023, 0x2024, 0x2031, 0x2041, 0x2074};
        char text[33] = "";
        for (const uint16_t open : kOpen)
            for (unsigned i = 0; open == op && i < size && i < 16; ++i) {
                text[2 * i] = "0123456789abcdef"[p[i] >> 4];
                text[2 * i + 1] = "0123456789abcdef"[p[i] & 15];
                text[2 * i + 2] = 0;
            }
        line("link: mac: first %04x of %u bytes %s", op, size, text);
    }

    __attribute__((minsize)) void command(const uint8_t *c, unsigned n)
    {
        const uint32_t op = u16(c);
        const uint8_t *p = c + 3;
        const unsigned size = n - 3;
        first(op, p, size);
        switch (op) {
        case 0x0405: line("link: mac: connect (classic)"); break;
        case 0x0406: if (size >= 3) line("link: mac: disconnect %x, reason %02x", u16(p), p[2]); break;
        case 0x0408: line("link: mac: stop connecting (classic)"); break;
        case 0x0409: line("link: mac: accept (classic)"); break;
        case 0x040b: line("link: mac: has a key for the device"); break;
        case 0x040c: line("link: mac: has no key for the device"); break;
        case 0x0411: line("link: mac: authenticate"); break;
        case 0x0413: line("link: mac: encrypt (classic)"); break;
        // Sound of a call: the plain commands, then those that name the coding and the way the sound takes. Way 0 is this UART.
        case 0x0428: if (size >= 17) line("link: mac: call sound for %x, format=%x packets=%x", u16(p), u16(p + 12), u16(p + 15)); break;
        case 0x0429: if (size >= 21) line("link: mac: accepts call sound, format=%x packets=%x", u16(p + 16), u16(p + 19)); break;
        case 0x043d: if (size >= 58) line("link: mac: call sound for %x, coding=%u way=%u/%u packets=%x", u16(p), p[10], p[50], p[51], u16(p + 56)); break;
        case 0x043e: if (size >= 56) line("link: mac: accepts call sound, coding=%u way=%u/%u", p[14], p[54], p[55]); break;
        case 0x042a: if (size >= 7) line("link: mac: refuses call sound, reason %02x", p[6]); break;
        case 0x042b: if (size >= 9) line("link: mac: can show/type=%u outside data=%u wants=%u", p[6], p[7], p[8]); break;
        case 0x042c: line("link: mac: number accepted"); break;
        case 0x042d: line("link: mac: number refused"); break;
        case 0x042e: line("link: mac: passkey given"); break;
        case 0x042f: line("link: mac: no passkey"); break;
        case 0x0434: if (size >= 7) line("link: mac: refuses the pairing, reason %02x", p[6]); break;
        case 0x200d:
            if (size < 25) break;
            if (!p[4]) target(p + 5);
            line("link: mac: connect (LE, old command) list=%u peer type=%u own type=%u scan=%u/%u", p[4], p[5], p[12], u16(p), u16(p + 2));
            break;
        case 0x2043: {
            if (size < 10) break;
            if (!p[0]) target(p + 2);
            // For each radio mode: scan interval and window, connection interval from and to, latency, timeout.
            const bool one = size >= 26;
            line("link: mac: connect (LE) list=%u own type=%u peer type=%u modes=%x scan=%u/%u interval=%u-%u latency=%u timeout=%u", p[0], p[1], p[2],
                 p[9], one ? u16(p + 10) : 0, one ? u16(p + 12) : 0, one ? u16(p + 14) : 0, one ? u16(p + 16) : 0, one ? u16(p + 18) : 0,
                 one ? u16(p + 20) : 0);
            break;
        }
        case 0x200e: line("link: mac: stop connecting (LE), device seen %u times, last kind=%x modes=%u/%u strength=%d", seen_, kind_, first_, second_,
                          strength_); break;
        case 0x2010: line("link: mac: empty the list of devices to connect to"); break;
        case 0x2011: if (size >= 7) { target(p); line("link: mac: add a device to the list, type=%u", p[0]); } break;
        case 0x2012: line("link: mac: take a device off the list"); break;
        case 0x0c3f: case 0x2014: {
            unsigned channels = 0;
            for (unsigned i = 0; i < size; ++i) channels += unsigned(__builtin_popcount(p[i]));
            line("link: mac: %s may use %u channels", op == 0x2014 ? "LE" : "classic", channels);
            break;
        }
        case 0x2013:
            if (size >= 10) line("link: mac: change %x to interval=%u-%u latency=%u timeout=%u", u16(p), u16(p + 2), u16(p + 4), u16(p + 6),
                 u16(p + 8));
            break;
        case 0x2019: line("link: mac: encrypt (LE)"); break;
        case 0x201a: line("link: mac: gives the LE key"); break;
        case 0x201b: line("link: mac: has no LE key"); break;
        case 0x2027: line("link: mac: add a device to the list of private addresses"); break;
        case 0x202d: if (size >= 1) line("link: mac: private addresses on=%u", p[0]); break;
        case 0x2032: if (size >= 5) line("link: mac: radio mode of %x: send=%x receive=%x", u16(p), p[3], p[4]); break;
        default: break;
        }
    }

    __attribute__((minsize)) void event(const uint8_t *e, unsigned n)
    {
        const uint8_t *p = e + 2;
        const unsigned size = n - 2;
        switch (e[0]) {
        case 0x03: if (size >= 11) line("link: chip: connected (classic) status=%02x handle=%x", p[0], u16(p + 1)); break;
        case 0x04: if (size >= 10) line("link: chip: a device wants to connect (classic), kind=%u", p[9]); break;
        case 0x05:
            if (size >= 4) line("link: chip: disconnected %x status=%02x reason=%02x; asked mac=%u device=%u, sent by itself=%u, last question=%02x answered=%u",
                                u16(p + 1), p[0], p[3], fromMac_, fromDevice_, pushed_, asked_, unsigned(!open_));
            fromMac_ = fromDevice_ = pushed_ = 0;
            asked_ = 0;
            open_ = false;
            if (voiceOn_ && u16(p + 1) == voice_) {
                line("link: call sound was %u pieces from the mac, %u from the device, %u of them damaged", spoken_[1], spoken_[0], damaged_);
                voiceOn_ = false;
            }
            break;
        case 0x06: if (size >= 3) line("link: chip: authenticated status=%02x handle=%x", p[0], u16(p + 1)); break;
        case 0x08: case 0x59: if (size >= 4) line("link: chip: encryption status=%02x handle=%x on=%u", p[0], u16(p + 1), p[3]); break;
        case 0x2c:
            if (size < 17) break;
            line("link: chip: call sound status=%02x handle=%x kind=%u interval=%u pieces=%u/%u coding=%u", p[0], u16(p + 1), p[9], p[10], u16(p + 12),
                 u16(p + 14), p[16]);
            if (p[0]) break;
            voice_ = u16(p + 1);
            voiceOn_ = true;
            spoken_[0] = spoken_[1] = damaged_ = 0;
            break;
        case 0x30: if (size >= 3) line("link: chip: key refreshed status=%02x handle=%x", p[0], u16(p + 1)); break;
        // Command complete and command status: only those that failed. The number is the command's.
        case 0x0e: if (size >= 4 && p[3]) failed(u16(p + 1), p[3]); break;
        case 0x0f: if (size >= 4 && p[0]) failed(u16(p + 2), p[0]); break;
        case 0x16: line("link: chip: asks for a PIN"); break;
        case 0x17: line("link: chip: asks for the key"); break;
        case 0x18: if (size >= 23) line("link: chip: new key, kind=%u", p[22]); break;
        case 0x31: line("link: chip: asks what the mac can show and type"); break;
        case 0x32: if (size >= 9) line("link: chip: the device can show/type=%u outside data=%u wants=%u", p[6], p[7], p[8]); break;
        case 0x33: line("link: chip: number to compare"); break;
        case 0x34: line("link: chip: asks for a passkey"); break;
        case 0x36: if (size >= 1) line("link: chip: paired (classic) status=%02x", p[0]); break;
        case 0x3b: line("link: chip: passkey to type on the device"); break;
        case 0x3e: if (size >= 2) le(p, size); break;
        default: break;
        }
    }

    __attribute__((minsize)) void failed(uint32_t op, uint8_t status)
    {
        // The same command failing the same way over and over is one piece of news.
        if (op == failedOp_ && status == failedStatus_) { ++failedAgain_; return; }
        if (failedAgain_) line("link: chip: that %u times more", failedAgain_);
        failedOp_ = op;
        failedStatus_ = status;
        failedAgain_ = 0;
        line("link: chip: command %04x failed, status=%02x", op, status);
    }

    __attribute__((minsize)) void le(const uint8_t *p, unsigned size)
    {
        switch (p[0]) {
        case 0x01: case 0x0a: case 0x29: {
            // Status, handle, role, peer type, address; the newer events have two more addresses before the interval.
            const unsigned at = p[0] == 0x01 ? 12 : 24;
            if (size < at + 6) break;
            line("link: chip: connected (LE) status=%02x handle=%x role=%u peer type=%u interval=%u latency=%u timeout=%u; device seen %u times, last kind=%x "
                 "modes=%u/%u strength=%d; answers to scans=%u", p[1], u16(p + 2), p[4], p[5], u16(p + at), u16(p + at + 2), u16(p + at + 4), seen_, kind_,
                 first_, second_, strength_, answers_);
            break;
        }
        case 0x03:
            if (size >= 10) line("link: chip: %x changed status=%02x interval=%u latency=%u timeout=%u", u16(p + 2), p[1], u16(p + 4),
                 u16(p + 6), u16(p + 8));
            break;
        case 0x04:
            if (size >= 6) line("link: chip: the device's features status=%02x handle=%x long packets=%u 2M=%u", p[1], u16(p + 2), p[4] >> 5 & 1, p[5] & 1);
            break;
        case 0x05: line("link: chip: asks for the LE key"); break;
        case 0x07: if (size >= 9) line("link: chip: packet length send=%u receive=%u", u16(p + 3), u16(p + 7)); break;
        case 0x08: if (size >= 2) line("link: chip: own public key status=%02x", p[1]); break;
        case 0x09: case 0x1e: if (size >= 2) line("link: chip: shared secret status=%02x", p[1]); break;
        case 0x0c: if (size >= 6) line("link: chip: radio mode status=%02x send=%u receive=%u", p[1], p[4], p[5]); break;
        case 0x0d:
            // The first report of the event: kind, address with its type, radio modes, strength.
            // A device that answers a scan has heard this one.
            if (size >= 4 && p[2] & 8) ++answers_;
            if (size >= 16 && same(p + 4)) {
                if (!seen_++) line("link: chip: the wanted device is near, kind=%x modes=%u/%u strength=%d", u16(p + 2), p[11], p[12], int(int8_t(p[15])));
                kind_ = u16(p + 2);
                first_ = p[11];
                second_ = p[12];
                strength_ = int8_t(p[15]);
            }
            break;
        default: break;
        }
    }
    // Type and address. A type of 2 or 3 is one of 0 or 1 that the chip has resolved.
    bool same(const uint8_t *p) const
    {
        for (unsigned i = 1; i < 7; ++i) if (p[i] != target_[i]) return false;
        return (p[0] & 1) == (target_[0] & 1);
    }

    __attribute__((minsize)) void data(const uint8_t *d, unsigned n, bool mac)
    {
        // Handle and flags, length; then L2CAP's length and channel. Only the first piece of a message has them.
        if (n < 9 || (u16(d) >> 12 & 3) == 1) return;
        const uint32_t channel = u16(d + 6);
        const uint8_t *p = d + 8;
        const unsigned size = n - 8;
        const char *who = mac ? "mac" : "device";
        if (channel == 6 || channel == 7) pairing(p, size, who);
        else if (channel == 4) attribute(p, size, mac, who);
        else if (channel == 1 || channel == 5) signal(p, size, who);
    }

    // Sound of a call: how many pieces, never what they hold. Bits 13:12 say that the chip lost some of one.
    void voice(const uint8_t *d, bool mac)
    {
        ++spoken_[mac];
        if (!mac && u16(d) >> 12 & 3) ++damaged_;
    }

    __attribute__((minsize)) void pairing(const uint8_t *p, unsigned size, const char *who)
    {
        if ((p[0] == 1 || p[0] == 2) && size >= 7)
            line("link: %s: pairing %s, can show/type=%u outside data=%u wants=%02x key size=%u keys=%02x/%02x", who, p[0] == 1 ? "request" : "answer", p[1], p[2],
                 p[3], p[4], p[5], p[6]);
        else if (p[0] == 5 && size >= 2) line("link: %s: pairing FAILED, reason %02x", who, p[1]);
        else if (p[0] == 0x0b && size >= 2) line("link: %s: security request, wants=%02x", who, p[1]);
        // 3 confirm, 4 random, 6 to a keys, c public key, d check, e key press. Their contents stay out of the log.
        else line("link: %s: pairing step %02x", who, p[0]);
    }

    __attribute__((minsize)) void attribute(const uint8_t *p, unsigned size, bool mac, const char *who)
    {
        const uint8_t op = p[0];
        if (op == 0x1b || op == 0x1d || op == 0x23) { ++pushed_; return; }
        if (op == 0x01 && size >= 5) {
            // "Not found" is how each search ends.
            if (p[4] != 0x0a) line("link: %s: refuses question %02x at %x, error %02x", who, p[1], u16(p + 2), p[4]);
            if (!mac) open_ = false;
            return;
        }
        if ((op == 0x02 || op == 0x03) && size >= 3) line("link: %s: messages of up to %u bytes", who, u16(p + 1));
        // Questions are even, answers odd. 0x52 and 0xd2 want no answer.
        if (op & 1) { if (!mac) open_ = false; return; }
        if (!mac) { ++fromDevice_; return; }
        ++fromMac_;
        if (op == 0x52 || op == 0xd2 || op == 0x1e) return;
        asked_ = op;
        open_ = true;
    }

    __attribute__((minsize)) void signal(const uint8_t *p, unsigned size, const char *who)
    {
        if (size < 4) return;
        const uint8_t *q = p + 4;
        const unsigned rest = size - 4;
        if (p[0] == 0x01 && rest >= 2) line("link: %s: signal refused, reason %u", who, u16(q));
        else if (p[0] == 0x02 && rest >= 4) line("link: %s: open service %x", who, u16(q));
        else if (p[0] == 0x03 && rest >= 8) line("link: %s: service opened, result %u/%u", who, u16(q + 4), u16(q + 6));
        else if (p[0] == 0x05 && rest >= 6) line("link: %s: service set up, result %u", who, u16(q + 4));
        else if (p[0] == 0x06) line("link: %s: close service", who);
        else if (p[0] == 0x12 && rest >= 8) line("link: %s: wants interval=%u-%u latency=%u timeout=%u", who, u16(q), u16(q + 2), u16(q + 4), u16(q + 6));
        else if (p[0] == 0x13 && rest >= 2) line("link: %s: interval answer %u", who, u16(q));
    }

    Out out_;
    Stream mac_, chip_;
    uint8_t target_[7] = {};
    unsigned lines_ = 0, seen_ = 0, kind_ = 0, first_ = 0, second_ = 0;
    int strength_ = 0;
    uint32_t failedOp_ = 0, failedAgain_ = 0, fromMac_ = 0, fromDevice_ = 0, pushed_ = 0;
    uint32_t voice_ = 0, spoken_[2] = {}, damaged_ = 0;
    uint8_t failedStatus_ = 0, asked_ = 0;
    bool open_ = false, voiceOn_ = false;
    uint32_t answers_ = 0, known_ = 0;
    uint16_t commands_[128] = {};
};

}  // namespace a14
