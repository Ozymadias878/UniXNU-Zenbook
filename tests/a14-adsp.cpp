// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Wall -Wextra -fsanitize=address,undefined -I package/yoga-usb tests/a14-adsp.cpp && ./a.out [qcadsp8380.mbn adsp_dtbs.elf]
#include "A14Adsp.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
using Bytes = std::vector<uint8_t>;
using a14::SignedImage;

static void put(Bytes &b, uint32_t at, uint32_t value) { std::memcpy(&b.at(at), &value, 4); }

static constexpr uint32_t kBase = 0x87e00000, kRoom = 0x10000;

// Three headers: the file's own, one piece at kBase + 0x1000 (0x100 of 0x2000 bytes), one at kBase, the hashes.
static Bytes sample()
{
    Bytes b(0x1000);
    const uint8_t head[] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    std::memcpy(b.data(), head, sizeof head);
    put(b, 28, 52); b[42] = 32; b[44] = 4;
    const uint32_t rows[4][8] = {{0, 0, 0, 0, 52 + 128, 0, 7 << 24, 0}, {1, 0x400, 0, kBase + 0x1000, 0x100, 0x2000, 1 << 27 | 5, 0},
                                 {1, 0x500, 0, kBase, 0x80, 0x80, 1 << 27 | 6, 0}, {0, 0x800, 0, 0, 0x98, 0x98, 2 << 24, 0}};
    std::memcpy(&b[52], rows, sizeof rows);
    return b;
}

// Places the image as the kernel does; the sanitizer watches both sides.
static void place(const SignedImage &image, uint32_t room)
{
    Bytes memory(room), meta(image.metaBytes());
    std::memcpy(meta.data(), image.file, image.headBytes);
    std::memcpy(meta.data() + image.headBytes, image.file + image.hashFrom, image.hashBytes);
    for (uint32_t i = 0; i < image.count; ++i) {
        if (!image.loads(i)) continue;
        const auto p = image.piece(i);
        std::memcpy(memory.data() + p.at, image.file + p.from, p.bytes);
        std::memset(memory.data() + p.at + p.bytes, 0, p.room - p.bytes);
    }
}

// The always-on processor: answers on a ring, or never.
struct Aop {
    uint32_t w[0x100] = {0x4d41494c, 1};
    bool answers = true;
    std::string heard;
    unsigned waits = 0;
    Aop() { w[3] = 0xffff; w[13] = 0x100; w[14] = 0x200; }
    uint32_t read(uint32_t at) { return w[at]; }
    void write(uint32_t at, uint32_t v) { w[at] = v; }
    void wait() { ++waits; }
    void ring() {
        if (!answers) return;
        if (w[9] == 0xffff) w[10] = 0xffff;
        if (w[11] == 0xffff) { w[5] = 0xffff; if (w[6] == 0xffff) w[12] = 0xffff; }
        if (w[0x80]) { heard.assign(reinterpret_cast<char *>(&w[0x81])); w[0x80] = 0; }
    }
};

struct Words {
    std::vector<uint32_t> w = std::vector<uint32_t>(0x400);
    uint32_t read(uint32_t at) { return w.at(at / 4); }
    void write(uint32_t at, uint32_t v) { w.at(at / 4) = v; }
};

int main(int argc, char **argv)
{
    const Bytes good = sample();
    SignedImage image;
    CHECK(image.open(good.data(), uint32_t(good.size()), kBase, kRoom));
    CHECK(image.count == 4 && image.headBytes == 180 && image.hashFrom == 0x800 && image.metaBytes() == 180 + 0x98 && image.movable);
    CHECK(image.span() == 0x3000 && image.piece(1).at == 0x1000 && image.piece(2).at == 0 && image.loads(1) && !image.loads(0) && !image.loads(3));
    place(image, kRoom);
    { SignedImage i; CHECK(!i.open(good.data(), uint32_t(good.size()), kBase, 0x2000)); }
    { Bytes b = good; put(b, 52 + 32 + 24, 5); put(b, 52 + 64 + 24, 6); SignedImage i, j;
      CHECK(i.open(b.data(), uint32_t(b.size()), kBase, kRoom) && !i.movable && !j.open(b.data(), uint32_t(b.size()), kBase - 0x1000, kRoom)); }
    uint32_t state = 7;
    const auto random = [&] { state ^= state << 13; state ^= state >> 17; return state ^= state << 5; };
    const uint32_t odd[] = {0, 1, 0x7f, 0x1000, 0x10000, kBase, 0x7fffffff, 0x80000000, 0xfffff000, 0xffffffff};
    unsigned taken = 0;
    for (unsigned n = 0; n < 200000; ++n) {
        Bytes b = good;
        for (unsigned k = 1 + random() % 3; k--;) put(b, 28 + 4 * (random() % 38), random() % 2 ? odd[random() % 10] : random());
        b.resize(random() % 4 ? b.size() : random() % b.size());
        b.shrink_to_fit();
        SignedImage i;
        if (i.open(b.data(), uint32_t(b.size()), kBase, kRoom)) { ++taken; place(i, kRoom); }
    }
    CHECK(taken > 100);

    Bytes header(4096);
    std::memcpy(header.data(), "A14ADSP1", 8); put(header, 8, 4097); put(header, 12, 100); put(header, 16, 5);
    a14::AdspFiles files;
    CHECK(files.open(header.data()) && files.bytes() == 4096 * 4 && files.program(header.data()) == header.data() + 3 * 4096 && files.crc == 5 && !files.marked);
    put(header, files.kMarkAt, 1); CHECK(files.open(header.data()) && files.marked);
    put(header, 12, 0xffffffff); CHECK(!files.open(header.data()));

    const char *on = "{class: image, res: load_state, name: adsp, val: on}";
    { Aop a; a14::PowerMailbox<Aop> m(a); CHECK(m.open() && m.send(on) && a.heard == on && !a.waits); }
    { Aop a; for (int i : {5, 9, 10, 11, 12}) a.w[i] = 0xffff; a14::PowerMailbox<Aop> m(a); CHECK(m.open() && m.send(on) && a.heard == on); }
    { Aop a; a.answers = false; a14::PowerMailbox<Aop> m(a); CHECK(!m.open() && a.waits == 1000); }
    { Aop a; a14::PowerMailbox<Aop> m(a); CHECK(m.open()); a.answers = false; CHECK(!m.send(on) && !a.w[0x80]); }
    { Aop a; a.w[14] = 0x3c0; a14::PowerMailbox<Aop> m(a); CHECK(!m.open()); }

    {
        Words m;
        const uint32_t out = 0x100, in = 0x300;
        for (uint32_t at = out; at < out + 340; at += 4) m.write(at, 0x77);
        const uint32_t its[5] = {0x504d5324, 0x101, 2, 2 << 16 | 16, 1};
        for (uint32_t i = 0; i < 5; ++i) m.write(in + 4 * i, its[i]);
        a14::StateTalk<Words> t(m, out, in);
        t.begin();
        CHECK(m.read(out) == 0x504d5324 && m.read(out + 4) == 0x101 && m.read(out + 8) == 2 << 16 && m.read(out + 12) == (1 << 16 | 16) && !m.read(out + 16));
        CHECK(!std::memcmp(&m.w[(out + 20) / 4], "master-kernel\0\0\0", 16) && !m.read(out + 36) && !m.read(out + 336) && !m.read(out + 340));
        CHECK(!t.answer() && !m.read(out + 16));                                  // what the small image left is not a restart
        m.write(in + 16, 0); CHECK(t.answer() && !m.read(out + 16) && !t.answer());
        m.write(in + 16, 1); CHECK(t.answer() && m.read(out + 16) == 2);
        m.write(in + 4, 0); CHECK(!t.answer() && m.read(out + 4) == 0x101);         // it writes its version last
        m.write(in + 4, 2); CHECK(t.answer() && m.read(out + 4) == 2 && m.read(out + 16) == 2);
        for (uint32_t i = 0; i < 5; ++i) CHECK(m.read(in + 4 * i) == (i == 1 ? 2 : i == 4 ? 1 : its[i]));
    }

    const uint32_t bases[2][2] = {{0x87e00000, 0x3a00000}, {0x8b800000, 0x80000}};
    for (int f = 1; f < argc && f < 3; ++f) {
        std::ifstream in(argv[f], std::ios::binary);
        const Bytes real((std::istreambuf_iterator<char>(in)), {});
        SignedImage i;
        CHECK(i.open(real.data(), uint32_t(real.size()), bases[f - 1][0], bases[f - 1][1]));
        place(i, bases[f - 1][1]);
        std::printf("%s: %u headers, %x bytes of memory, %u of headers and hashes, movable=%d\n", argv[f], i.count, i.span(), i.metaBytes(), i.movable);
    }
    std::puts("A14 ADSP PASS");
}
