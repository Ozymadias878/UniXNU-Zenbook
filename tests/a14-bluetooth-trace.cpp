// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-bluetooth/A14BtTrace.h: a keyboard is found, connected, paired and used, cut into pieces of every size. Each step has
// its line, and no line holds an address, a key, a passkey or what was typed.
#include "A14BtTrace.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

using Bytes = std::vector<uint8_t>;
struct Say {
    std::vector<std::string> *lines;
    void operator()(const char *format, ...) const {
        char text[256];
        va_list list;
        va_start(list, format);
        CHECK(std::vsnprintf(text, sizeof text, format, list) < int(sizeof text));
        va_end(list);
        lines->push_back(text);
    }
};
static Bytes operator+(Bytes a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static Bytes command(uint16_t op, Bytes p) { return Bytes{1, uint8_t(op), uint8_t(op >> 8), uint8_t(p.size())} + p; }
static Bytes event(uint8_t code, Bytes p) { return Bytes{4, code, uint8_t(p.size())} + p; }
static Bytes acl(uint16_t handle, uint16_t channel, Bytes p)
{
    const unsigned n = unsigned(p.size());
    return Bytes{2, uint8_t(handle), uint8_t(handle >> 8), uint8_t(n + 4), uint8_t((n + 4) >> 8), uint8_t(n), uint8_t(n >> 8), uint8_t(channel),
                 uint8_t(channel >> 8)} + p;
}
static Bytes fill(uint8_t value, unsigned count) { return Bytes(count, value); }

int main()
{
    // Whatever must stay out of the log is made of these bytes: a5 the address, 5a keys and typing.
    const Bytes address = fill(0xa5, 6);
    struct Step { bool mac; Bytes bytes; };
    std::vector<Step> steps = {
        {true, command(0x2043, Bytes{0, 1, 1} + address + Bytes{1, 0x60, 0, 0x30, 0, 0x18, 0, 0x28, 0, 0, 0, 0x2a, 0, 0, 0, 0, 0})},
        {false, event(0x0f, {0, 1, 0x43, 0x20})},
        {false, event(0x3e, Bytes{0x0d, 1, 0x13, 0, 1} + address + Bytes{1, 0, 0xff, 0x7f, 0xc4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0x5a, 0x5a, 0x5a})},
        {false, event(0x3e, Bytes{0x0a, 0, 0x40, 0, 0, 1} + address + fill(0, 12) + Bytes{0x18, 0, 0, 0, 0x2a, 0, 0})},
        {false, event(0x3e, {0x04, 0, 0x40, 0, 0x3d, 0x01, 0, 0, 0, 0, 0, 0})},
        {false, event(0x3e, {0x07, 0x40, 0, 0xfb, 0, 0x48, 8, 0x1b, 0, 0x48, 1})},
        {false, event(0x3e, {0x0c, 0, 0x40, 0, 2, 1})},
        {true, acl(0x0040, 6, {1, 4, 0, 0x0d, 16, 0x0b, 0x0b})},
        {false, acl(0x2040, 6, {2, 2, 0, 0x0d, 16, 0x03, 0x03})},
        {true, acl(0x0040, 6, Bytes{0x0c} + fill(0x5a, 64))},
        {false, acl(0x2040, 6, Bytes{4} + fill(0x5a, 16))},
        {true, command(0x2019, Bytes{0x40, 0} + fill(0x5a, 26))},
        {false, event(0x08, {0, 0x40, 0, 1})},
        {true, acl(0x0040, 4, {0x02, 0xf7, 0})},
        {false, acl(0x2040, 4, {0x03, 0x17, 0})},
        {true, acl(0x0040, 4, {0x0a, 0x21, 0})},
        {false, acl(0x2040, 4, {0x01, 0x0a, 0x21, 0, 0x05})},
        {false, acl(0x2040, 4, Bytes{0x1b, 0x22, 0} + fill(0x5a, 8))},
        {false, acl(0x1040, 4, fill(0x5a, 20))},        // a later piece
        {true, acl(0x0040, 4, {0x0a, 0x23, 0})},
        {false, acl(0x2040, 6, {5, 8})},
        {false, event(0x05, {0, 0x40, 0, 0x08})},
        {true, command(0x040b, address + fill(0x5a, 16))},
        {true, command(0x042e, address + fill(0x5a, 4))},
        {false, event(0x18, address + fill(0x5a, 16) + Bytes{4})},
        {false, event(0x3b, address + fill(0x5a, 4))},
        {false, event(0x33, address + fill(0x5a, 4))},
        {false, event(0x07, Bytes{0} + address + fill(0x5a, 248))},
        {false, event(0x0e, {1, 0x03, 0x20, 0})},
        {false, event(0x0e, {1, 0x41, 0x20, 0x0c})},
        {false, event(0x0e, {1, 0x41, 0x20, 0x0c})},
        {false, event(0x0f, {0x12, 1, 0x43, 0x20})},
        {false, Bytes{3, 0x40, 0, 4, 1, 2, 3, 4}},      // sound
        {true, command(0x0406, {0x40, 0, 0x13})},
        {true, command(0x2014, {0xff, 0xff, 0xff, 0xff, 7})},
        // A call: macOS asks for its sound, two pieces go out, three come in, one of them damaged.
        {true, command(0x0428, {0x40, 0, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0a, 0, 0x60, 0, 1, 0xc8, 3})},
        {true, command(0x043d, Bytes{0x40, 0} + fill(0, 8) + Bytes{2} + fill(0, 39) + Bytes{0, 0, 0, 0, 0x0d, 0, 0xc8, 3, 2})},
        {false, event(0x2c, Bytes{0, 0x81, 0} + address + Bytes{2, 12, 4, 60, 0, 60, 0, 2})},
        {true, Bytes{3, 0x81, 0, 4} + fill(0x5a, 4)},
        {false, Bytes{3, 0x81, 0, 4} + fill(0x5a, 4)},
        {false, Bytes{3, 0x81, 0x10, 4} + fill(0x5a, 4)},
        {true, Bytes{3, 0x81, 0, 4} + fill(0x5a, 4)},
        {false, Bytes{3, 0x81, 0, 4} + fill(0x5a, 4)},
        {false, event(0x05, {0, 0x81, 0, 0x13})},
    };
    const std::vector<std::string> expected = {
        "link: mac: connect (LE) list=0 own type=1 peer type=1 modes=1 scan=96/48 interval=24-40 latency=0 timeout=42",
        "link: chip: the wanted device is near, kind=13 modes=1/0 strength=-60",
        "link: chip: connected (LE) status=00 handle=40 role=0 peer type=1 interval=24 latency=0 timeout=42; device seen 1 times, last kind=13 modes=1/0 "
        "strength=-60; answers to scans=0",
        "link: chip: the device's features status=00 handle=40 long packets=1 2M=1",
        "link: chip: packet length send=251 receive=27",
        "link: chip: radio mode status=00 send=2 receive=1",
        "link: mac: pairing request, can show/type=4 outside data=0 wants=0d key size=16 keys=0b/0b",
        "link: device: pairing answer, can show/type=2 outside data=0 wants=0d key size=16 keys=03/03",
        "link: mac: pairing step 0c",
        "link: device: pairing step 04",
        "link: mac: encrypt (LE)",
        "link: chip: encryption status=00 handle=40 on=1",
        "link: mac: messages of up to 247 bytes",
        "link: device: messages of up to 23 bytes",
        "link: device: refuses question 0a at 21, error 05",
        "link: device: pairing FAILED, reason 08",
        "link: chip: disconnected 40 status=00 reason=08; asked mac=3 device=0, sent by itself=1, last question=0a answered=0",
        "link: mac: has a key for the device",
        "link: mac: passkey given",
        "link: chip: new key, kind=4",
        "link: chip: passkey to type on the device",
        "link: chip: number to compare",
        "link: chip: command 2041 failed, status=0c",
        "link: chip: that 1 times more",
        "link: chip: command 2043 failed, status=12",
        "link: mac: disconnect 40, reason 13",
        "link: mac: LE may use 35 channels",
        "link: mac: call sound for 40, format=60 packets=3c8",
        "link: mac: call sound for 40, coding=2 way=0/0 packets=3c8",
        "link: chip: call sound status=00 handle=81 kind=2 interval=12 pieces=60/60 coding=2",
        "link: chip: disconnected 81 status=00 reason=13; asked mac=0 device=0, sent by itself=0, last question=00 answered=1",
        "link: call sound was 2 pieces from the mac, 3 from the device, 1 of them damaged",
    };
    std::mt19937 random(1);
    for (unsigned most : {1u, 2u, 3u, 7u, 16u, 100u, 2048u}) {
        std::vector<std::string> lines;
        a14::BtTrace<Say> trace(Say{&lines});
        for (const Step &s : steps)
            for (size_t at = 0; at < s.bytes.size();) {
                const size_t n = std::min<size_t>(s.bytes.size() - at, 1 + random() % most);
                // Each piece on its own, so that the sanitizer sees a look past its end.
                const Bytes piece(s.bytes.begin() + long(at), s.bytes.begin() + long(at + n));
                s.mac ? trace.fromMac(piece.data(), n) : trace.fromChip(piece.data(), n);
                at += n;
            }
        // The first use of each command has a line of its own, with values only where these are harmless.
        unsigned firsts = 0;
        for (size_t i = 0; i < lines.size();) {
            if (lines[i].rfind("link: mac: first ", 0)) { ++i; continue; }
            for (const char *secret : {"a5", "5a"}) CHECK(lines[i].find(secret) == std::string::npos);
            lines.erase(lines.begin() + long(i));
            ++firsts;
        }
        CHECK(firsts == 8);
        for (size_t i = 0; i < lines.size() || i < expected.size(); ++i) {
            const std::string is = i < lines.size() ? lines[i] : "", want = i < expected.size() ? expected[i] : "";
            if (is != want) { std::printf("line %zu\n is   %s\n want %s\n", i, is.c_str(), want.c_str()); return 1; }
            for (const char *secret : {"a5", "5a", "165", "23130", "1515870810"}) CHECK(is.find(secret) == std::string::npos);
        }
    }
    // Packets of any kind and length, and noise: no look past the end, and the lines come to an end.
    std::vector<std::string> lines;
    a14::BtTrace<Say> trace(Say{&lines});
    for (unsigned round = 0; round < 300000; ++round) {
        Bytes b(random() % 72);
        for (uint8_t &x : b) x = uint8_t(random());
        static constexpr uint16_t kOps[] = {0x0406, 0x042b, 0x0434, 0x200d, 0x2043, 0x2011, 0x2013, 0x202d, 0x2032, 0x0428, 0x0429, 0x043d, 0x043e, 0x042a};
        static constexpr uint16_t kChannels[] = {1, 4, 5, 6, 7};
        Bytes packet;
        switch (random() % 5) {
        case 0: packet = command(kOps[random() % 14], b); break;
        case 1: packet = event(uint8_t(random() % 0x60), b); break;
        case 2: packet = acl(uint16_t(random()), kChannels[random() % 5], b); break;
        case 3: packet = Bytes{3, uint8_t(random()), uint8_t(random()), uint8_t(b.size())} + b; break;
        default: b.insert(b.begin(), uint8_t(random() % 0x2a)); packet = event(0x3e, b); break;
        }
        if (round == 200000) trace.reset();
        random() & 1 ? trace.fromMac(packet.data(), packet.size()) : trace.fromChip(packet.data(), packet.size());
    }
    CHECK(lines.size() == trace.kMostLines);
    std::puts("a14-bluetooth-trace: PASS");
}
