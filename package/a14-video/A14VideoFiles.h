// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>
#include "../yoga-usb/A14Adsp.h"

// The video decoder's firmware on the drive, and what the secure firmware is asked about it. Nothing here touches hardware.
namespace a14 {

// Where the header of a14-adsp.bin names a14-video.bin: the drive's sector (512 bytes) of its first block, 8 bytes, 0 for none.
// tools/deploy-usb-root.ps1 writes it. Bytes 20 to 32 of that header are the marks.
constexpr uint32_t kVideoFileAt = 64;

// a14-video.bin, which tools/deploy-usb-root.ps1 makes from the files in Windows: a page of header, then each file from a page's start, one
// after the other. Header: "A14VIDE1", the number of files, a zero word, then 48 bytes for each: its name (32 bytes, zeros after it), its
// bytes, where it starts in a14-video.bin, the CRC-32 of its bytes and a zero word.
struct VideoFiles {
    static constexpr uint32_t kPage = 4096, kMost = 4, kMostBytes = 16u << 20, kFirst = 16, kEntry = 48;
    struct File {
        char name[33];
        uint32_t bytes, at, crc;
    };
    File files[kMost] = {};
    uint32_t count = 0, end = 0;    // end: the bytes of a14-video.bin

    static uint32_t whole(uint32_t bytes) { return (bytes + kPage - 1) & ~(kPage - 1); }
    bool open(const uint8_t *header) {
        static const char magic[] = "A14VIDE1";
        count = end = 0;
        for (unsigned i = 0; i < 8; ++i) if (header[i] != uint8_t(magic[i])) return false;
        const uint32_t n = word(header + 8);
        if (!n || n > kMost) return false;
        uint32_t next = kPage;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t *entry = header + kFirst + kEntry * i;
            File &file = files[i];
            memcpy(file.name, entry, 32);
            file.name[32] = 0;
            // What goes into the log: letters, digits, '.', '_' and '-'.
            for (unsigned c = 0; file.name[c]; ++c) {
                const char k = file.name[c];
                if (!((k >= 'a' && k <= 'z') || (k >= '0' && k <= '9') || k == '.' || k == '_' || k == '-')) return false;
            }
            file.bytes = word(entry + 32);
            file.at = word(entry + 36);
            file.crc = word(entry + 40);
            if (!file.name[0] || file.bytes < 52 || file.bytes > kMostBytes || file.at != next) return false;
            next += whole(file.bytes);
        }
        count = n;
        end = next;
        return true;
    }
};

// What the secure firmware checks first of a signed image: the file's headers, then its hashes with their signature. Returns its bytes, or
// 0 when it does not fit.
inline uint32_t videoMeta(const SignedImage &image, uint8_t *to, uint32_t room)
{
    if (image.metaBytes() > room) return 0;
    memcpy(to, image.file, image.headBytes);
    memcpy(to + image.headBytes, image.file + image.hashFrom, image.hashBytes);
    return image.metaBytes();
}

// The calls to the secure firmware's loader of signed images ("peripheral authentication service"), as Linux's qcom_scm.c makes them.
// Secure: call(function, kinds, a, b) returns Answer {error, value}: x0 and x1 after the call.
template<class Secure>
struct VideoAsk {
    static constexpr uint32_t kImage = 9;           // the video processor's number (Linux IRIS_PAS_ID)
    static constexpr uint32_t kHasCall = 0x42000601, kInit = 0x42000201, kStarts = 0x42000207;
    Secure &secure;
    explicit constexpr VideoAsk(Secure &s) : secure(s) {}

    // Whether the firmware knows the question "do you start image n" at all.
    bool canSay() {
        const auto a = secure.call(kHasCall, 1, 0x02000000u | 2u << 8 | 7u, 0);
        return !a.error && a.value;
    }
    // Bit n: the firmware says that it starts image n. 1 is the audio processor and 13 the GPU's, which both run on this laptop.
    uint64_t starts() {
        uint64_t mask = 0;
        for (uint32_t n = 0; n < 64; ++n) {
            const auto a = secure.call(kStarts, 1, n, 0);
            if (!a.error && a.value) mask |= 1ull << n;
        }
        return mask;
    }
    // Hands over what videoMeta() made, at `physical`. Both numbers 0: the firmware takes the file as the video processor's. This starts
    // nothing, and nothing has to be taken back: a later call with another file takes its place.
    auto accept(uint64_t physical) { return secure.call(kInit, 2 | 2 << 6, kImage, physical); }
};

// A stream match register of the SMMU that takes in a stream between 0x1940 and 0x195f. The video processor's two streams for pictures
// and data are 0x1940 and 0x1947 (Linux hamoa.dtsi); the one of its own program is not known.
inline bool videoStreamNear(uint32_t match)
{
    return match >> 31 && !((match ^ 0x1940u) & 0x7fe0u & ~(match >> 16));
}

}  // namespace a14
