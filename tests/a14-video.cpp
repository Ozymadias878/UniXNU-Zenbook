// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/a14-video/A14VideoFiles.h: the file that tools/deploy-usb-root.ps1 makes, an image laid out like Qualcomm's video
// firmware (the hashes last, pieces without bytes), what the secure firmware is handed, the calls to it against a model that knows their
// numbers, and which SMMU match registers count as near the decoder's streams.
//   g++ -std=c++20 -fsanitize=address,undefined -I package/a14-video tests/a14-video.cpp -o /tmp/a14-video && /tmp/a14-video
// With a file as an argument it reads that file as a14-video.bin and prints what it holds (for the output of the PowerShell function).
#include "A14VideoFiles.h"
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

struct Answer { int64_t error; uint64_t value; };

// The secure firmware, as far as these calls go: it starts images 1, 13 and 36, and takes for image 9 only what is at `good`.
struct Model {
    struct Call { uint32_t function, kinds; uint64_t a, b; };
    std::vector<Call> calls;
    uint64_t good = 0;
    bool knowsQuestion = true;
    Answer call(uint32_t function, uint32_t kinds, uint64_t a, uint64_t b) {
        calls.push_back({function, kinds, a, b});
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

    std::puts("a14-video PASS");
    return 0;
}
