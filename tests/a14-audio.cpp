// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined tests/a14-audio.cpp && ./a.out
#include "../package/yoga-usb/A14Smem.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

struct Memory {
    std::vector<uint32_t> words = std::vector<uint32_t>(0x8000 / 4);
    uint32_t read(uint32_t offset) const {
        if (offset % 4 || offset / 4 >= words.size()) { std::printf("read of %x\n", offset); std::abort(); }
        return words[offset / 4];
    }
    void put(uint32_t offset, uint32_t value) { words.at(offset / 4) = value; }
};
using Smem = a14::Smem<Memory>;

static constexpr uint32_t kSize = 0x8000, kTable = 0x7000, kBase = 0x2000, kBytes = 0x1000;

static Memory sample()
{
    Memory m;
    m.put(kTable, 0x434f5424); m.put(kTable + 4, 1); m.put(kTable + 8, 2);
    // An empty entry first, then the partition of hosts 0 and 2, with 128-byte cache lines.
    const uint32_t e = kTable + 32 + 48;
    m.put(e, kBase); m.put(e + 4, kBytes); m.put(e + 12, 2 << 16); m.put(e + 16, 128);
    m.put(kBase, 0x54525024); m.put(kBase + 4, 2 << 16); m.put(kBase + 8, kBytes);
    // Uncached: item 443 (60 bytes and 4 of padding), item 7 (8 bytes behind 8 of front padding).
    uint32_t at = 32;
    m.put(kBase + at, 0xa5a5 | 443 << 16); m.put(kBase + at + 4, 64); m.put(kBase + at + 8, 4);
    const uint32_t states = kBase + at + 16;
    m.put(states, 0x504d5324); m.put(states + 4, 1); m.put(states + 8, 2); m.put(states + 12, 16 | 2 << 16);
    std::memcpy(&m.words[(states + 20) / 4], "slave-kernel", 12); m.put(states + 36, 6);
    std::memcpy(&m.words[(states + 40) / 4], "sixteen-letters!", 16); m.put(states + 56, 9);
    at += 16 + 64;
    m.put(kBase + at, 0xa5a5 | 7 << 16); m.put(kBase + at + 4, 8); m.put(kBase + at + 8, 8 << 16);
    at += 16 + 8 + 8;
    m.put(kBase + 12, at);
    // Cached: item 480, 256 bytes below its 128-byte header slot.
    const uint32_t cached = kBytes - 128;
    m.put(kBase + cached, 0xa5a5 | 480u << 16); m.put(kBase + cached + 4, 256);
    m.put(kBase + 16, cached - 256);
    return m;
}

int main()
{
    Memory m = sample();
    Smem smem(m, kSize);
    CHECK(smem.open(0, 5) == Smem::NoPartition);
    CHECK(smem.open(2, 0) == Smem::Fine && smem.open(0, 2) == Smem::Fine);
    std::string seen;
    CHECK(smem.items([&](const Smem::Item &i) { seen += std::to_string(i.id) + ":" + std::to_string(i.bytes) + " "; }) == Smem::Fine);
    CHECK(seen == "443:60 7:8 480:256 ");
    CHECK(smem.find(443).offset == kBase + 48 && smem.find(7).offset == kBase + 32 + 80 + 24);
    CHECK(smem.find(480).offset == kBase + kBytes - 128 - 256 && smem.find(429).offset == 0);
    seen.clear();
    CHECK(smem.states(smem.find(443), [&](const char *n, uint32_t v) { seen += std::string(n) + "=" + std::to_string(v) + " "; }) == 2);
    CHECK(seen == "slave-kernel=6 sixteen-letters!=9 ");
    CHECK(smem.states(smem.find(7), [](const char *, uint32_t) {}) == -1 && smem.states(Smem::Item{}, [](const char *, uint32_t) {}) == -1);

    // Damaged memory never causes a read outside it (Memory::read aborts), and always ends.
    uint32_t state = 1;
    const auto random = [&] { state ^= state << 13; state ^= state >> 17; return state ^= state << 5; };
    const uint32_t odd[] = {0, 1, 3, 16, 0xa5a5, 0x7fffffff, 0x80000000, 0xfffffff0, 0xffffffff, kBytes, kSize};
    for (unsigned round = 0; round < 200000; ++round) {
        Memory bad = sample();
        for (unsigned n = 1 + random() % 3; n--;) {
            const uint32_t spots[] = {kTable + 4 * (random() % 32), kBase + 4 * (random() % 40), kBase + kBytes - 128 + 4 * (random() % 4)};
            bad.put(spots[random() % 3], random() % 2 ? odd[random() % 11] : random());
        }
        Smem s(bad, kSize);
        if (s.open(0, 2)) continue;
        s.items([](const Smem::Item &) {});
        s.states(s.find(443), [](const char *, uint32_t) {});
    }
    std::puts("A14 audio PASS");
}
