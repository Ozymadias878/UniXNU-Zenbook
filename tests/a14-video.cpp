// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/a14-video/A14VideoFiles.h: the file that tools/deploy-usb-root.ps1 makes, an image laid out like Qualcomm's video
// firmware (the hashes last, pieces without bytes), what the secure firmware is handed, the calls to it against a model that knows their
// numbers, which SMMU match registers count as near the decoder's streams, and package/a14-video/A14VideoPower.h against a model of the two
// clock controllers: the order of the steps, the step that is named when one fails, and that nothing but the listed registers is written.
//   g++ -std=c++20 -fsanitize=address,undefined -I package/a14-video tests/a14-video.cpp -o /tmp/a14-video && /tmp/a14-video
// With a file as an argument it reads that file as a14-video.bin and prints what it holds (for the output of the PowerShell function).
#include "A14VideoFiles.h"
#include "A14VideoBoot.h"
#include "A14VideoTalk.h"
#include "A14VideoMmu.h"
#include "A14VideoPower.h"
#include <map>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static uint32_t crc32(const uint8_t *data, size_t bytes)
{
    uint32_t crc = ~0u;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = crc & 1 ? 0xedb88320u ^ crc >> 1 : crc >> 1;
    }
    return ~crc;
}

static void put(std::vector<uint8_t> &to, size_t at, uint32_t value)
{
    for (int i = 0; i < 4; ++i) to[at + i] = uint8_t(value >> 8 * i);
}

// A 32-bit ELF image: the headers' own piece first, then `loads` pieces of code at 0xf500000 on, one piece that has room but no bytes, an
// empty one, and the hashes, first or last.
static std::vector<uint8_t> image(bool hashesLast, uint32_t hashBytes = 0x1268, bool movable = true)
{
    const uint32_t count = 6, headers = 52 + 32 * count, codeAt = 0x1000, codeBytes = 0x3000, hashAt = hashesLast ? 0x5000 : 0x400;
    std::vector<uint8_t> file(0x5000 + (hashesLast ? hashBytes : 0), 0);
    const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
    memcpy(file.data(), ident, sizeof ident);
    put(file, 28, 52);
    file[42] = 32;
    file[44] = uint8_t(count);
    const uint32_t code = (movable ? 1u << 27 : 0) | 5, data = (movable ? 1u << 27 : 0) | 6;
    const uint32_t pieces[count][8] = {
        {0, 0, 0, 0, headers, 0, 7u << 24, 0},
        {1, codeAt, 0xf500000, 0xf500000, codeBytes, codeBytes, code, 0x1000},
        {1, codeAt + codeBytes, 0xf600000, 0xf600000, 0, 0x5000, data, 0x1000},        // room without bytes
        {1, codeAt + codeBytes, 0xf500000, 0xf500000, 0, 0, movable ? 1u << 27 : 0, 0},   // nothing
        {1, codeAt + codeBytes, 0xfbff000, 0xfbff000, 0x20, 0x20, data, 0x1000},
        {0, hashAt, 0, 0, hashBytes, hashBytes, 2u << 24, 0x1000},
    };
    // The hashes come second in some files and last in others.
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t from = hashesLast ? i : i == 0 ? 0 : i == 1 ? 5 : i - 1;
        for (unsigned f = 0; f < 8; ++f) put(file, 52 + 32 * i + 4 * f, pieces[from][f]);
    }
    for (uint32_t i = 0; i < codeBytes + 0x20; ++i) file[codeAt + i] = uint8_t(i * 7 + 1);
    for (uint32_t i = 0; i < hashBytes; ++i) file[hashAt + i] = uint8_t(0xa0 + i % 13);
    return file;
}

// a14-video.bin as tools/deploy-usb-root.ps1 (New-VideoImage) writes it.
static std::vector<uint8_t> pack(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &files)
{
    std::vector<uint8_t> out(4096, 0);
    memcpy(out.data(), "A14VIDE1", 8);
    put(out, 8, uint32_t(files.size()));
    for (size_t i = 0; i < files.size(); ++i) {
        const size_t entry = 16 + 48 * i, at = out.size();
        memcpy(out.data() + entry, files[i].first.data(), files[i].first.size());
        put(out, entry + 32, uint32_t(files[i].second.size()));
        put(out, entry + 36, uint32_t(at));
        put(out, entry + 40, crc32(files[i].second.data(), files[i].second.size()));
        out.insert(out.end(), files[i].second.begin(), files[i].second.end());
        out.resize((out.size() + 4095) & ~size_t(4095), 0);
    }
    return out;
}

// Sixteen table pages at 0x9a0000000, as the kernel side has them.
struct MmuPool {
    static constexpr uint32_t count = 20;
    std::vector<uint64_t> words = std::vector<uint64_t>(512 * count, 0);
    struct Page { uint64_t *words; uint64_t physical; };
    Page page(uint32_t n) { return {words.data() + 512 * n, 0x9a0000000ull + 4096ull * n}; }
};

struct Answer { int64_t error; uint64_t value; };

// The secure firmware, as far as these calls go: it starts images 1, 13 and 36, and takes for image 9 only what is at `good`.
struct Model {
    struct Call { uint32_t function, kinds; uint64_t a, b, c, d; };
    std::vector<Call> calls;
    uint64_t good = 0;
    bool knowsQuestion = true;
    Answer call(uint32_t function, uint32_t kinds, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
        calls.push_back({function, kinds, a, b, c, d});
        if (function == 0x42000202) {           // memory: three numbers
            CHECK(kinds == 3 && a == 9 && !d);
            return {0, 0};
        }
        if (function == 0x42000205 || function == 0x42000206) {     // start, stop: the image's number only
            CHECK(kinds == 1 && a == 9 && !b && !c && !d);
            return {0, 0};
        }
        if (function == 0x42000c08) {           // protected ranges: four numbers
            CHECK(kinds == 4);
            return {0, 0};
        }
        if (function == 0x42000601) {
            CHECK(kinds == 1 && a == (0x02000000u | 2u << 8 | 7u));
            return {0, knowsQuestion};
        }
        if (function == 0x42000207) {
            CHECK(kinds == 1);
            return {0, a == 1 || a == 13 || a == 36};
        }
        CHECK(function == 0x42000201);
        CHECK(kinds == (2u | 2u << 6));          // two arguments, the second an address that is read and written
        CHECK(a == 9);
        return b == good ? Answer{0, 0} : Answer{0, uint64_t(-22)};
    }
};

static int show(const char *path)
{
    FILE *f = std::fopen(path, "rb");
    CHECK(f);
    std::vector<uint8_t> all;
    uint8_t part[65536];
    for (size_t n; (n = std::fread(part, 1, sizeof part, f)) > 0;) all.insert(all.end(), part, part + n);
    std::fclose(f);
    a14::VideoFiles files;
    CHECK(all.size() >= 4096 && files.open(all.data()));
    CHECK(files.end == all.size());
    for (uint32_t i = 0; i < files.count; ++i) {
        const auto &file = files.files[i];
        a14::SignedImage image;
        const bool crc = crc32(all.data() + file.at, file.bytes) == file.crc;
        const bool fits = image.open(all.data() + file.at, file.bytes, 0x87700000, 0x700000);
        std::printf("%s bytes=%u at=%u crc=%d fits=%d headers=%u hashes=%u span=%x\n", file.name, file.bytes, file.at, crc, fits,
                    fits ? image.headBytes : 0, fits ? image.hashBytes : 0, fits ? image.span() : 0);
        CHECK(crc && fits);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1) return show(argv[1]);

    // ---- The file on the drive ----
    const auto first = image(true), second = image(false, 0x12c0);
    auto packed = pack({{"qcvss8380_pa.mbn", first}, {"qcvss8380.mbn", second}});
    a14::VideoFiles files;
    CHECK(files.open(packed.data()));
    CHECK(files.count == 2 && files.end == packed.size());
    CHECK(!strcmp(files.files[0].name, "qcvss8380_pa.mbn") && !strcmp(files.files[1].name, "qcvss8380.mbn"));
    CHECK(files.files[0].at == 4096 && files.files[0].bytes == first.size());
    CHECK(files.files[1].at == 4096 + a14::VideoFiles::whole(uint32_t(first.size())) && files.files[1].bytes == second.size());
    CHECK(crc32(packed.data() + files.files[1].at, files.files[1].bytes) == files.files[1].crc);
    // A name of 32 bytes has no zero after it in the header, and still ends.
    {
        auto full = pack({{std::string(32, 'a'), first}});
        CHECK(files.open(full.data()) && strlen(files.files[0].name) == 32);
    }
    // What is not such a file.
    const auto refused = [&](void (*change)(std::vector<uint8_t> &)) {
        auto bad = packed;
        change(bad);
        a14::VideoFiles f;
        return !f.open(bad.data()) && f.count == 0;
    };
    CHECK(refused([](std::vector<uint8_t> &b) { b[7] = '2'; }));
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 8, 0); }));
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 8, 5); }));
    CHECK(refused([](std::vector<uint8_t> &b) { b[16] = 0; }));                        // no name
    CHECK(refused([](std::vector<uint8_t> &b) { b[17] = '%'; }));                      // a name that could upset the log
    CHECK(refused([](std::vector<uint8_t> &b) { b[17] = 'Q'; }));
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 16 + 32, 51); }));              // too small for an image
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 16 + 32, (16u << 20) + 1); }));
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 16 + 36, 8192); }));            // not right after the header
    CHECK(refused([](std::vector<uint8_t> &b) { put(b, 16 + 48 + 36, 4096); }));       // on top of the first file
    // An old a14-adsp.bin has zeros where the file is named, and a header of zeros is no file.
    {
        std::vector<uint8_t> zeros(4096, 0);
        CHECK(!files.open(zeros.data()));
    }

    // ---- An image like the video firmware, and what the secure firmware gets of it ----
    for (const bool last : {true, false}) {
        const uint32_t hashBytes = last ? 0x1268 : 0x12c0;
        const auto file = image(last, hashBytes);
        a14::SignedImage img;
        CHECK(img.open(file.data(), uint32_t(file.size()), 0x87700000, 0x700000));
        CHECK(img.movable && img.headBytes == 52 + 32 * 6 && img.hashBytes == hashBytes && img.hashFrom == (last ? 0x5000u : 0x400u));
        CHECK(img.low == 0xf500000 && img.span() == 0x700000);      // to the page after 0xfbff020
        std::vector<uint8_t> meta(8192, 0xee);
        CHECK(a14::videoMeta(img, meta.data(), 8192) == img.headBytes + hashBytes);
        CHECK(!memcmp(meta.data(), file.data(), img.headBytes));
        CHECK(!memcmp(meta.data() + img.headBytes, file.data() + img.hashFrom, hashBytes));
        CHECK(meta[img.headBytes + hashBytes] == 0xee);
        CHECK(a14::videoMeta(img, meta.data(), img.headBytes + hashBytes - 1) == 0);
        // It has to fit the decoder's memory.
        a14::SignedImage small;
        CHECK(!small.open(file.data(), uint32_t(file.size()), 0x87700000, 0x6ff000));
    }
    {
        // An image that can't move has to be built for the decoder's memory, and this one is not.
        const auto fixed = image(true, 0x1268, false);
        a14::SignedImage img;
        CHECK(!img.open(fixed.data(), uint32_t(fixed.size()), 0x87700000, 0x700000));
        CHECK(img.open(fixed.data(), uint32_t(fixed.size()), 0xf500000, 0x700000));
        // Cut short, or without hashes.
        CHECK(!img.open(fixed.data(), 0x2000, 0xf500000, 0x700000));
        auto bare = image(true);
        put(bare, 52 + 32 * 5 + 24, 0);
        a14::SignedImage none;
        CHECK(!none.open(bare.data(), uint32_t(bare.size()), 0x87700000, 0x700000));
    }

    // ---- The calls ----
    {
        Model model;
        a14::VideoAsk<Model> ask(model);
        CHECK(ask.canSay());
        CHECK(ask.starts() == (1ull << 1 | 1ull << 13 | 1ull << 36));
        CHECK(model.calls.size() == 65);
        model.good = 0x8a000000;
        Answer a = ask.accept(0x89000000);
        CHECK(a.error == 0 && a.value == uint64_t(-22));
        a = ask.accept(0x8a000000);
        CHECK(a.error == 0 && a.value == 0);
        CHECK(model.calls.size() == 67 && model.calls.back().b == 0x8a000000);
        model.knowsQuestion = false;
        CHECK(!ask.canSay());
        // Stage 2: memory, start, protected ranges, stop.
        a = ask.place(0x87700000, 0x700000);
        CHECK(!a.error && !a.value && model.calls.back().function == 0x42000202 && model.calls.back().b == 0x87700000 &&
              model.calls.back().c == 0x700000);
        a = ask.start();
        CHECK(!a.error && !a.value && model.calls.back().function == 0x42000205);
        a = ask.protect();
        const Model::Call &g = model.calls.back();
        CHECK(g.function == 0x42000c08 && g.a == 0 && g.b == 0x25800000 && g.c == 0x01000000 && g.d == 0x24800000);
        CHECK(a14::kVideoSharedAt >= g.a + g.b && a14::kVideoSharedAt % 0x100000 == 0);   // the queues lie above what is protected
        CHECK(g.c + g.d == g.b);            // the second range ends where the first does
        a = ask.stop();
        CHECK(!a.error && !a.value && model.calls.back().function == 0x42000206);
    }

    // ---- What the SMMU noted ----
    {
        struct Io { std::map<uint32_t, uint32_t> r; uint32_t read(uint32_t at) { return r.count(at) ? r[at] : 0; } } io;
        CHECK(!a14::smmuRefusal(io).any());
        io.r = {{0, 0x200401}, {0x48, 2}, {0x50, 0x12}, {0x54, 0x00001942}, {0x40, 0x1000}, {0x44, 0}};
        const a14::SmmuRefusal r = a14::smmuRefusal(io);
        CHECK(r.any() && r.who() == 0x1942 && r.address == 0x1000 && r.control == 0x200401 && r.kind == 0x12);
        io.r = {{0x48, ~0u}};
        CHECK(!a14::smmuRefusal(io).any());         // a block that does not answer
    }

    // ---- The clocks and power domains ----
    {
        // The two controllers as far as these steps go. `broken` names one register that never reports what is waited for.
        struct Chip {
            std::map<uint32_t, uint32_t> r;
            std::vector<std::pair<uint32_t, uint32_t>> writes;
            uint32_t broken = ~0u;
            bool dead = false, isCc = false;
            unsigned waited = 0;
            uint32_t read(uint32_t at) { return dead ? ~0u : r.count(at) ? r[at] : 0; }
            void delay(unsigned us) { waited += us; }
            void write(uint32_t at, uint32_t v) {
                writes.push_back({at, v});
                if (dead) return;
                r[at] = v;
                if (!isCc) return;
                using P = a14::VideoPower<Chip, Chip>;
                if (at == P::Pll0 + 4 && v == 1 && (r[P::Pll0] & 4) && broken != P::Pll0) r[P::Pll0] |= P::PllLocked;
                if (at == P::Pll0 + 4 && v == 0) r[P::Pll0] &= ~P::PllLocked;
                if ((at == P::CoreSource || at == P::EngineSource) && broken != at) r[at] &= ~1u;      // the new setting is taken at once
                if (at == P::ControlDomain || at == P::CoreDomain) {
                    if (broken == at) return;
                    r[at + 4] = v & 1 ? 1u << 15 : 1u << 16;
                }
                if (at == P::Control || at == P::Core || at == P::Engine)
                    r[at] = (v & 1) && broken != at ? v & ~P::Off : v | P::Off;
            }
        };
        using P = a14::VideoPower<Chip, Chip>;
        const auto fresh = [](Chip &gcc, Chip &cc) {
            gcc = Chip{};
            cc = Chip{};
            cc.isCc = true;
            // As the laptop's firmware leaves them (a14-usb-48): gates off, domains down, branches off.
            gcc.r = {{P::GccAhb, 1u << 31}, {P::GccXo, 1u << 31}, {P::GccAxi, 0x80200000}};
            cc.r = {{P::ControlDomain, 1}, {P::ControlDomain + 4, 1u << 15}, {P::CoreDomain, 1}, {P::CoreDomain + 4, 1u << 15},
                    {P::Control, P::Off}, {P::Core, P::Off}, {P::Engine, P::Off}};
        };
        Chip gcc, cc;
        fresh(gcc, cc);
        P power{gcc, cc};
        CHECK(power.on() == 0);
        CHECK((gcc.r[P::GccAhb] & 1) && (gcc.r[P::GccXo] & 1) && (gcc.r[P::GccAxi] & 5) == 1);     // on, and out of reset
        CHECK((cc.r[P::Pll0] & (P::PllLocked | 5)) == (P::PllLocked | 5) && (cc.r[P::Pll0 + 0x10] & 0xffff) == 0x15 && cc.r[P::Pll0 + 0x14] == 0xe000);
        CHECK((cc.r[P::CoreSource + 4] & 0x10371f) == (1u << 20 | 1u << 8 | 3));        // the PLL, halved
        CHECK((cc.r[P::EngineSource + 4] & 0x10371f) == (1u << 20 | 1u << 8 | 1));      // the PLL, whole
        CHECK(!(cc.r[P::ControlDomain] & 1) && (cc.r[P::ControlDomain] >> 11 & 1) && (cc.r[P::ControlDomain] >> 12 & 0xfff) == 0x226);
        CHECK(!(cc.r[P::CoreDomain] & 1) && (cc.r[P::Control] & 1) && (cc.r[P::Core] & 1) && (cc.r[P::Engine] & 1));
        // The order: the gates, the PLL, the sources, the controller's domain, the reset, its clock, then the core's domain and clocks.
        const auto first = [](const Chip &c, uint32_t at) {
            for (size_t i = 0; i < c.writes.size(); ++i) if (c.writes[i].first == at) return int(i);
            return -1;
        };
        CHECK(first(cc, P::Pll0 + 0x10) < first(cc, P::CoreSource + 4) && first(cc, P::EngineSource + 4) < first(cc, P::ControlDomain));
        CHECK(first(cc, P::ControlDomain) < first(cc, P::Control) && first(cc, P::Control) < first(cc, P::CoreDomain));
        CHECK(first(cc, P::CoreDomain) < first(cc, P::Core) && first(cc, P::Core) < first(cc, P::Engine));
        // Nothing but these registers is written.
        for (const auto &w : gcc.writes) CHECK(w.first == P::GccAhb || w.first == P::GccXo || w.first == P::GccAxi);
        for (const auto &w : cc.writes) {
            const uint32_t at = w.first;
            CHECK(at <= 0x38 || at == 0x80f4 || at == 0x8150 || at == 0x8124 || at == P::CoreSource || at == P::CoreSource + 4 ||
                  at == P::EngineSource || at == P::EngineSource + 4 || at == P::ControlDomain || at == P::CoreDomain || at == P::Control ||
                  at == P::Core || at == P::Engine);
        }
        // Off: both domains down, the PLL stopped, the gates as they were found.
        CHECK(power.off() == 3);
        CHECK(gcc.r[P::GccAhb] == 1u << 31 && gcc.r[P::GccXo] == 1u << 31 && gcc.r[P::GccAxi] == 0x80200000);
        CHECK(!(cc.r[P::Pll0] & 1) && cc.r[P::Pll0 + 4] == 0 && !(cc.r[P::Pll0] & P::PllLocked));
        CHECK(!(cc.r[P::CoreSource + 4] & 0x71f) && !(cc.r[P::EngineSource + 4] & 0x71f));
        CHECK((cc.r[P::ControlDomain] & 1) && (cc.r[P::CoreDomain] & 1) && !(cc.r[P::Control] & 1) && !(cc.r[P::Core] & 1) && !(cc.r[P::Engine] & 1));
        // A second on() after off() works the same.
        CHECK(power.on() == 0 && power.off() == 3);

        // Each step that can fail is named, and off() after it leaves the gates off.
        const struct { uint32_t broken; int step; } kFails[] = {{P::Pll0, 2}, {P::CoreSource, 3}, {P::EngineSource, 4}, {P::ControlDomain, 5},
                                                              {P::Control, 6}, {P::CoreDomain, 7}, {P::Core, 8}, {P::Engine, 9}};
        for (const auto &f : kFails) {
            fresh(gcc, cc);
            cc.broken = f.broken;
            CHECK(power.on() == f.step);
            if (f.step <= 5) CHECK(!(gcc.r[P::GccAxi] & 1) && cc.r[P::Control] == P::Off);      // nothing of the decoder got a clock
            (void)power.off();
            CHECK(!(gcc.r[P::GccAhb] & 1) && !(gcc.r[P::GccXo] & 1) && !(gcc.r[P::GccAxi] & 5));
        }
        // A clock controller that does not answer: step 1, and nothing is written to it, on the way up or down.
        fresh(gcc, cc);
        cc.dead = true;
        CHECK(power.on() == 1 && cc.writes.empty());
        CHECK(power.off() == 0 && cc.writes.empty());
        CHECK(!(gcc.r[P::GccAhb] & 1) && !(gcc.r[P::GccXo] & 1));
        // A PLL that runs already is left as it is.
        fresh(gcc, cc);
        cc.r[P::Pll0] = P::PllLocked | 7;
        cc.r[P::Pll0 + 4] = 1;
        cc.r[P::Pll0 + 0x10] = 0x99;
        CHECK(power.on() == 0 && cc.r[P::Pll0 + 0x10] == 0x99);
    }

    // ---- The SMMU's match registers: bit 31 in use, bits 30 to 16 the bits that do not count, bits 14 to 0 the stream ----
    CHECK(a14::videoStreamNear(1u << 31 | 0x1940));
    CHECK(a14::videoStreamNear(1u << 31 | 0x1947));
    CHECK(a14::videoStreamNear(1u << 31 | 0x1942));
    CHECK(a14::videoStreamNear(1u << 31 | 0x195f));
    CHECK(!a14::videoStreamNear(0x1940));                           // not in use
    CHECK(!a14::videoStreamNear(1u << 31 | 0x1960));
    CHECK(!a14::videoStreamNear(1u << 31 | 0x1920));
    CHECK(!a14::videoStreamNear(1u << 31 | 0x0940));
    CHECK(!a14::videoStreamNear(1u << 31 | 0x0800));                // the camera's
    CHECK(a14::videoStreamNear(1u << 31 | 0x00ffu << 16 | 0x1900));   // 0x1900 to 0x19ff
    CHECK(a14::videoStreamNear(1u << 31 | 0x7fffu << 16));            // everything
    CHECK(!a14::videoStreamNear(1u << 31 | 0x001fu << 16 | 0x1900));  // 0x1900 to 0x191f

    // ---- The translation in the SMMU ----
    {
        // The SMMU as a14-usb-50 found it: 117 stream places, 74 banks behind 128 register pages, banks 0 to 4, 72 and 73 in use.
        struct Smmu {
            std::map<uint32_t, uint32_t> r, mask;      // mask: the bits that a register keeps
            std::vector<std::pair<uint32_t, uint32_t>> writes;
            uint32_t deaf = ~0u;        // a bank that keeps nothing
            uint32_t read(uint32_t at) { return r.count(at) ? r[at] : 0; }
            void write(uint32_t at, uint32_t v) {
                writes.push_back({at, v});
                if (deaf != ~0u && at >= (128 + deaf) << 12 && at < (129 + deaf) << 12) return;
                if (at % 4096 == 0x58 && at >= 0x80000) { r[at] &= ~v; return; }        // fault status: written bits are forgotten
                r[at] = mask.count(at) ? v & mask[at] : v;
            }
        };
        const auto fresh = [](Smmu &smmu) {
            smmu = Smmu{};
            smmu.r = {{0x20, 0x4c017e75}, {0x24, 0x6000004a}, {0x28, 0x5222}};
            const uint32_t match[] = {0x800001a0, 0x80000520, 0x80001420, 0x80001460, 0x80021c00, 0x80000480, 0x80000800};
            const uint32_t to[] = {0, 1, 2, 72, 3, 4, 73};
            for (unsigned i = 0; i < 7; ++i) { smmu.r[0x800 + 4 * i] = match[i]; smmu.r[0xc00 + 4 * i] = to[i]; }
            for (uint32_t b : {0u, 1u, 2u, 3u, 4u}) smmu.r[(128 + b) << 12] = 0x1027;
        };
        // Walks the tables as the SMMU does. 0: nothing there.
        const auto walk = [](MmuPool &pool, uint32_t address) -> uint64_t {
            const uint64_t *table = pool.words.data();
            const uint32_t index[3] = {address >> 30, address >> 21 & 511, address >> 12 & 511};
            for (unsigned level = 0; level < 3; ++level) {
                const uint64_t e = table[index[level]];
                if ((e & 3) != 3) return 0;
                if (level == 2) return e;
                const uint64_t next = e & 0xfffffffff000ull;
                CHECK(next >= 0x9a0000000ull && next < 0x9a0000000ull + 4096 * MmuPool::count);
                table = pool.words.data() + 512 * ((next - 0x9a0000000ull) / 4096);
            }
            return 0;
        };
        Smmu smmu;
        MmuPool pool;
        fresh(smmu);
        a14::VideoMmu<Smmu, MmuPool> mmu(smmu, pool);
        CHECK(mmu.route(0x1940) == a14::kMmuOdd && mmu.enable() == a14::kMmuOdd);      // not before the tables and the bank
        CHECK(mmu.map(0, 0x87700000, 0x700000) == a14::kMmuDone);
        CHECK(mmu.map(0x87700000, 0x87700000, 0x700000) == a14::kMmuDone);
        for (uint32_t done = 0; done < a14::VideoQueues::kRegion; done += 4096)
            CHECK(mmu.map(0x25800000 + done, 0x912345000ull + 2 * done, 4096) == a14::kMmuDone);     // scattered pages
        CHECK(mmu.used == 13);
        for (uint32_t done = 0; done < a14::VideoQueues::kRegion; done += 4096)         // the same memory at the second address
            CHECK(mmu.map(0xdfc00000 + done, 0x912345000ull + 2 * done, 4096) == a14::kMmuDone);
        CHECK(mmu.used == 16);                                                          // of the kernel's 20
        CHECK(mmu.map(0x40000000, 0x80000000, 4096) == a14::kMmuDone && mmu.used == 18);
        CHECK(mmu.map(0x80000000, 0x80000000, 4096) == a14::kMmuDone && mmu.used == 19);
        CHECK(mmu.map(0xc0400000, 0x80000000, 4096) == a14::kMmuDone && mmu.used == 20);
        CHECK(mmu.map(0x50000000, 0x80000000, 4096) == a14::kMmuNoPages);                // the pool is used up, and that is said
        CHECK(mmu.map(0x1000, 0x80000000, 4096) == a14::kMmuTaken);
        CHECK(mmu.map(0x1001, 0x80000000, 4096) == a14::kMmuOdd);
        CHECK(smmu.writes.empty());                                                     // the tables alone touch no register
        // The entries: the right memory, and the bits Linux sets for memory a device reads and writes.
        CHECK(walk(pool, 0) == (0x87700000ull | 0xf47));
        CHECK(walk(pool, 0x6ff000) == (0x87dff000ull | 0xf47) && walk(pool, 0x700000) == 0);
        CHECK(walk(pool, 0x87700000) == (0x87700000ull | 0xf47) && walk(pool, 0x87e00000) == 0 && walk(pool, 0x876ff000) == 0);
        CHECK(walk(pool, 0x25800000) == (0x912345000ull | 0xf47) && walk(pool, 0x25801000) == (0x912347000ull | 0xf47));
        CHECK(walk(pool, 0x25800000 + a14::VideoQueues::kRegion - 4096) != 0 && walk(pool, 0x25800000 + a14::VideoQueues::kRegion) == 0);
        CHECK(walk(pool, 0x257ff000) == 0 && walk(pool, 0x01000000) == 0);         // nothing inside the protected ranges but the program
        // The bank: the highest that nothing uses, below the port's own (73) and the one in use (72).
        CHECK(mmu.pick() == a14::kMmuDone && mmu.bank == 71 && mmu.base == (128 + 71) << 12);
        CHECK(mmu.enable() == a14::kMmuDone);
        const uint32_t cb = (128 + 71) << 12;
        CHECK(smmu.r[cb] == 0x1027 && smmu.r[cb + 0x30] == (32 | 0x100 | 0x400 | 0x3000 | 1u << 23) && smmu.r[cb + 0x10] == (2 | 0x10 | 7u << 15));
        CHECK(smmu.r[cb + 0x20] == 0xa0000000 && smmu.r[cb + 0x24] == (9 | 71u << 16) && smmu.r[cb + 0x38] == 0xf404ff44);
        CHECK(smmu.r[0x1000 + 4 * 71] == 0x1f300 && smmu.r[0x1800 + 4 * 71] == 1);
        // Switched on last, after the tables' address.
        CHECK(smmu.writes.back().first == cb && smmu.writes.back().second == 0x1027);
        // The stream: the first free place (7), target before match.
        CHECK(mmu.route(0x1940) == a14::kMmuDone && smmu.r[0x800 + 4 * 7] == (1u << 31 | 0x1940) && smmu.r[0xc00 + 4 * 7] == 71);
        CHECK(smmu.writes[smmu.writes.size() - 2].first == 0xc00 + 4 * 7 && smmu.writes.back().first == 0x800 + 4 * 7);
        CHECK(mmu.route(0x1940) == a14::kMmuTaken && mmu.route(0x0800) == a14::kMmuTaken);     // its own, and the camera's
        CHECK(mmu.route(0x1947) == a14::kMmuDone && smmu.r[0x800 + 4 * 8] == (1u << 31 | 0x1947) && mmu.streams == 2);
        // What it refused, once. Bit 10 alone, which the laptop's banks all show and keep, is nothing.
        CHECK(mmu.refused().status == 0);
        smmu.r[cb + 0x58] = 0x400; smmu.r[cb + 0x68] = 0x460d7f;
        CHECK(mmu.refused().status == 0);
        smmu.r[cb + 0x58] = 0;
        smmu.r[cb + 0x58] = 2; smmu.r[cb + 0x68] = 0x13; smmu.r[cb + 0x60] = 0x02000000; smmu.r[cb + 0x64] = 0;
        const auto refusal = mmu.refused();
        CHECK(refusal.status == 2 && refusal.kind == 0x13 && refusal.address == 0x02000000 && mmu.refused().status == 0);
        // Off: both streams gone, the bank off, and nobody else's place or bank written.
        mmu.off();
        CHECK(smmu.r[0x800 + 4 * 7] == 0 && smmu.r[0x800 + 4 * 8] == 0 && smmu.r[cb] == 0 && mmu.streams == 0);
        for (const auto &w : smmu.writes) {
            const uint32_t at = w.first;
            CHECK(at == 0x800 + 4 * 7 || at == 0x800 + 4 * 8 || at == 0xc00 + 4 * 7 || at == 0xc00 + 4 * 8 || at == 0x1000 + 4 * 71 ||
                  at == 0x1800 + 4 * 71 || (at >= cb && at < cb + 4096));
        }
        for (unsigned i = 0; i < 7; ++i) CHECK(smmu.r[0x800 + 4 * i] >> 31);
        // After off() the same bank is found again.
        CHECK(mmu.pick() == a14::kMmuDone && mmu.bank == 71);

        // A bank that keeps nothing is given up, switched off, and the next one below is taken.
        fresh(smmu);
        smmu.deaf = 71;
        a14::VideoMmu<Smmu, MmuPool> second(smmu, pool);
        second.used = 13;
        CHECK(second.pick() == a14::kMmuDone && second.bank == 71 && second.enable() == a14::kMmuRefused && !second.on);
        CHECK(second.route(0x1940) == a14::kMmuOdd);
        CHECK(second.pick(71) == a14::kMmuDone && second.bank == 70 && second.enable() == a14::kMmuDone);
        // As a14-usb-61 found the laptop: no bank reads 0. A bank that is off but has other bits is free; one that is on, or
        // that reads all ones, is not. off() leaves it as it was found.
        fresh(smmu);
        for (uint32_t b = 5; b < 73; ++b) smmu.r[(128 + b) << 12] = 0x100;
        smmu.r[(128 + 71) << 12] = ~0u;
        smmu.r[(128 + 70) << 12] = 0x101;
        a14::VideoMmu<Smmu, MmuPool> third(smmu, pool);
        third.used = 13;
        CHECK(third.pick() == a14::kMmuDone && third.bank == 69 && third.found == 0x100 && third.busy == 6);
        CHECK(third.enable() == a14::kMmuDone && third.kept == 0x1027);
        // As a14-usb-70v found it: bit 12 of the control word is not kept, and the attribute word keeps its kind only.
        third.off();
        smmu.mask[(128 + 69) << 12] = 0xfff;
        smmu.mask[0x1000 + 4 * 69] = 0x30000;
        smmu.r[((128 + 69) << 12) + 4] = 0x5a5a5a5a;
        CHECK(third.pick() == a14::kMmuDone && third.bank == 69 && third.enable() == a14::kMmuDone && third.kept == 0x27 && third.on);
        CHECK(third.back[2] == 0x10000 && third.back[5] == 1 && third.back[6] == 0 && third.back[3] == (32 | 0x100 | 0x400 | 0x3000 | 1u << 23));
        CHECK(third.route(0x1940) == a14::kMmuDone);
        third.off();
        // A bank whose kind does not become stage 1, or that does not come on, is still refused.
        smmu.mask[0x1000 + 4 * 69] = 0x20000;
        CHECK(third.pick() == a14::kMmuDone && third.enable() == a14::kMmuRefused);
        smmu.mask[0x1000 + 4 * 69] = ~0u;
        smmu.mask[(128 + 69) << 12] = 0x26;
        CHECK(third.pick() == a14::kMmuDone && third.enable() == a14::kMmuRefused);
        smmu.mask.clear();
        third.off();
        CHECK(smmu.r[(128 + 69) << 12] == 0x100);
        // No free bank, and an SMMU of another kind.
        fresh(smmu);
        for (uint32_t b = 0; b < 73; ++b) smmu.r[(128 + b) << 12] = 1;
        CHECK(second.pick() == a14::kMmuNoBank && second.busy == 73);
        fresh(smmu);
        smmu.r[0x20] |= 1u << 8;        // extended stream numbers: the match registers mean something else
        CHECK(second.pick() == a14::kMmuOdd);
        fresh(smmu);
        smmu.r[0x20] = ~0u;
        CHECK(second.pick() == a14::kMmuOdd);
    }

    // ---- The queues' table and the first words to the decoder's program ----
    {
        using Q = a14::VideoQueues;
        CHECK(Q::kBytes == 0x301000 && Q::kAll == 0x302000 && Q::kRegion == 0x400000 && Q::kFirstHeader == 288);
        std::vector<uint8_t> memory(Q::kAll, 0xee);
        Q::make(memory.data(), 0x01000000);
        // Linux's struct iris_hfi_queue_table_header and iris_hfi_queue_header, field by field.
        CHECK(Q::get(&memory[0]) == 0 && Q::get(&memory[4]) == 456 && Q::get(&memory[8]) == 288 && Q::get(&memory[12]) == 56);
        CHECK(Q::get(&memory[16]) == 3 && Q::get(&memory[20]) == 3 && !strcmp(reinterpret_cast<char *>(&memory[32]), "iris-hfi-queues"));
        for (uint32_t i = 0; i < 3; ++i) {
            const uint8_t *h = &memory[288 + 56 * i];
            CHECK(Q::get(h) == 1 && Q::get(h + 4) == 0x01000000 + 456 + i * 0x100000);
            CHECK(h[8] == i && h[9] == 0 && h[10] == 1 && h[11] == 1);             // queue_type, then header_type 0x0101
            CHECK(Q::get(h + 12) == 0x40000 && Q::get(h + 16) == 0 && Q::get(h + 20) == 0 && Q::get(h + 24) == 1 && Q::get(h + 28) == 1);
            CHECK(Q::get(h + 32) == (i == 2 ? 0u : 1u) && Q::get(h + 36) == 0 && Q::get(h + 48) == 0 && Q::get(h + 52) == 0);
            CHECK(Q::written(memory.data(), i) == 0);
        }
        CHECK(memory[456] == 0xee);                                 // the queues themselves are left
        CHECK(Q::get(&memory[Q::kBytes]) == 4096);                  // the note's size, as Linux writes it
        memory[288 + 56 + 52] = 9;
        CHECK(Q::written(memory.data(), 1) == 9);

        // The decoder's registers: `answer` appears in CTRL_STATUS after `after` reads.
        struct Vpu {
            std::vector<std::pair<uint32_t, uint32_t>> writes;
            uint32_t answer = 1, after = 3, reads = 0, waited = 0;
            uint32_t read(uint32_t at) { CHECK(at == 0xa004c); return ++reads > after ? answer : 0; }
            void write(uint32_t at, uint32_t v) { writes.push_back({at, v}); }
            void delay(unsigned us) { waited += us; }
        } vpu;
        const uint32_t status = a14::videoBoot(vpu, 0x01000000);
        CHECK(status == 1 && a14::videoReady(status) && vpu.reads == 4);
        const std::vector<std::pair<uint32_t, uint32_t>> expected = {{0xb0088, 0}, {0xa0064, 0x01000000}, {0xa0068, 0x400000},
            {0xa0054, 0x01000000}, {0xa0050, 1}, {0xa005c, 0x01301001}, {0xa0048, 1}, {0xa0058, 1}, {0xa0148, 1}, {0xa0168, 0}};
        CHECK(vpu.writes == expected);
        for (const auto &w : vpu.writes) CHECK(w.first < 0xc0000 || w.first >= 0xd0000);      // never the WRAPPER_TZ block
        // "I do not like the shared memory": no further word.
        vpu = Vpu{};
        vpu.answer = 4;
        CHECK(a14::videoBoot(vpu, 0x01000000) == 4 && !a14::videoReady(4) && vpu.writes.size() == 8);
        // No answer: 100 ms, then 0.
        vpu = Vpu{};
        vpu.after = ~0u;
        CHECK(a14::videoBoot(vpu, 0x01000000) == 0 && vpu.waited == 100000 && vpu.writes.size() == 8 && !a14::videoReady(0));
        CHECK(a14::videoReady(0x40000001) && !a14::videoReady(0x40000000) && !a14::videoReady(3));
    }

    {
        // The first messages. The model of the decoder's program reads the command queue when it is told to look, checks the
        // message as Linux's firmware interface describes it, and answers in the answer queue.
        using Q = a14::VideoQueues;
        using T = a14::VideoTalk;
        std::vector<uint8_t> memory(Q::kAll);
        Q::make(memory.data(), 0x01000000);
        uint8_t message[T::kMost];
        const uint32_t bytes = T::start(message);
        CHECK(bytes == 32 + 8 * 36 && Q::get(message) == bytes && Q::get(message + 4) == 0 && Q::get(message + 8) == 1 && Q::get(message + 28) == 8);
        const uint32_t types[8] = {0x01000001, 0x03000003, 0x03000004, 0x03000005, 0x03000006, 0x03000007, 0x03000008, 0x03000009};
        const uint32_t values[8] = {1, 8, 32, 16, 0, 1, 1, 1};
        for (uint32_t i = 0; i < 8; ++i) {
            const uint8_t *p = message + 32 + 36 * i;
            CHECK(Q::get(p) == 36 && Q::get(p + 4) == types[i] && Q::get(p + 8) == (i ? 0u : 7u) && Q::get(p + 12) == 1 && Q::get(p + 16) == 0);
            CHECK(Q::get(p + 20) == i + 1 && Q::get(p + 24) == 0 && Q::get(p + 28) == 0 && Q::get(p + 32) == values[i]);
        }
        uint8_t ask[T::kMost];
        const uint32_t askBytes = T::version(ask);
        CHECK(askBytes == 64 && Q::get(ask + 8) == 2 && Q::get(ask + 28) == 1 && Q::get(ask + 32) == 32 && Q::get(ask + 36) == 0x03000001);
        CHECK(Q::get(ask + 40) == 11 && Q::get(ask + 44) == 0);

        struct Program {
            std::vector<uint8_t> &memory;
            std::vector<std::pair<uint32_t, uint32_t>> writes;
            unsigned waited = 0, mode = 0;              // mode 1: says nothing, 2: refuses, 3 and 5: reports an error, 4: a broken answer
            void delay(unsigned us) { waited += us; }
            void answer(const std::vector<uint32_t> &words) {
                uint8_t *h = T::header(memory.data(), 1), *q = T::queue(memory.data(), 1);
                uint32_t write = Q::get(h + 52) * 4;
                for (uint32_t w : words) {
                    Q::put(q + write, w);
                    write = (write + 4) % Q::kQueueBytes;
                }
                Q::put(h + 52, write / 4);
            }
            void write(uint32_t at, uint32_t v) {
                writes.push_back({at, v});
                if (at != 0xa0150 || mode == 1) return;
                uint8_t *h = T::header(memory.data(), 0), *q = T::queue(memory.data(), 0);
                uint32_t read = Q::get(h + 48) * 4;
                const uint32_t write = Q::get(h + 52) * 4;
                CHECK(read != write);
                std::vector<uint8_t> m;
                for (uint32_t i = 0, n = Q::get(q + read); i < n; ++i) m.push_back(q[(read + i) % Q::kQueueBytes]);
                read = (read + uint32_t(m.size())) % Q::kQueueBytes;
                CHECK(read == write);
                Q::put(h + 48, read / 4);
                const uint32_t type = Q::get(&m[36]);
                if (mode == 4) answer({64, 0, 0, 0, 0, 0, 0, 1, 64, type, 1, 0, 0, 0, 0, 0});          // a packet longer than its message
                else if (type == 0x01000001) answer({64, 0, 1, 0, 0, 0, 0, 1, 32, mode == 3 ? 0x05000001u : type, mode == 2 ? 0u : mode == 3 ? 2u : mode == 5 ? 8u : 1u, 0, 0, 1, 0, 0});
                else if (type == 0x03000001) {
                    const char text[20] = "VIDEO.VPU.3.4\0-0042";                 // parts with a zero byte between them
                    std::vector<uint32_t> words = {84, 0, 2, 0, 0, 0, 0, 1, 52, type, 1, 7, 0, 9, 0, 0, 0, 0, 0, 0, 0};
                    memcpy(&words[16], text, 20);
                    answer(words);
                }
            }
        } program{memory, {}};
        T::Heard heard;
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 1);
        CHECK(heard.packets == 1 && heard.started == 1 && !heard.refused && !heard.error && !heard.other);
        CHECK(program.writes.front() == std::make_pair(0xa0150u, 1u) && program.writes.back() == std::make_pair(0xa001cu, 1u));
        CHECK(program.waited == 300 * 100);                             // 30 ms of silence after the answer, not the whole 500
        CHECK(a14::videoSay(program, memory.data(), ask, askBytes, heard, 500) == 1 && !strcmp(heard.version, "VIDEO.VPU.3.4 -0042"));
        for (const auto &w : program.writes) CHECK(w.first == 0xa0150 || w.first == 0xa001c);
        CHECK(Q::get(T::header(memory.data(), 0) + 48) == (bytes + askBytes) / 4 && Q::get(T::header(memory.data(), 1) + 48) == (64 + 84) / 4);
        // No answer: the whole time, 0. A refusal, an error and a broken answer are told apart.
        program.mode = 1;
        program.waited = 0;
        heard = T::Heard{};
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 0 && program.waited == 500000 && !heard.packets);
        Q::make(memory.data(), 0x01000000);
        program.mode = 2;
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 1 && heard.refused == 1 && !heard.started);
        program.mode = 3;
        heard = T::Heard{};
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 1 && heard.error == 0x05000001 && !heard.started);
        program.mode = 5;                                               // the flag "system error" on the answer itself
        heard = T::Heard{};
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 1 && heard.error == 0x01000001 && !heard.started);
        program.mode = 4;
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == -2);
        // The queue goes round its end: a message that starts 8 bytes before it arrives whole.
        Q::make(memory.data(), 0x01000000);
        for (uint32_t i : {0u, 1u}) {
            Q::put(T::header(memory.data(), i) + 48, (Q::kQueueBytes - 8) / 4);
            Q::put(T::header(memory.data(), i) + 52, (Q::kQueueBytes - 8) / 4);
        }
        program.mode = 0;
        heard = T::Heard{};
        CHECK(a14::videoSay(program, memory.data(), message, bytes, heard, 500) == 1 && heard.started == 1);
        CHECK(Q::get(T::header(memory.data(), 0) + 52) == (bytes - 8) / 4 && Q::get(T::header(memory.data(), 1) + 48) == (64 - 8) / 4);
        // A full queue and a message of a wrong length are refused; an answer that is too long empties the queue.
        Q::put(T::header(memory.data(), 0) + 48, Q::get(T::header(memory.data(), 0) + 52) + 4);
        CHECK(!T::send(memory.data(), message, bytes) && !T::send(memory.data(), message, 0) && !T::send(memory.data(), message, 30));
        Q::put(T::queue(memory.data(), 2), 2000);
        Q::put(T::header(memory.data(), 2) + 52, 500);
        uint8_t text[T::kMost];
        CHECK(T::take(memory.data(), 2, text, sizeof text) == -1 && T::take(memory.data(), 2, text, sizeof text) == 0);
    }

    std::puts("a14-video PASS");
    return 0;
}
