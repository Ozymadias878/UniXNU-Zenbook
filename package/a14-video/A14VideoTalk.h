// SPDX-License-Identifier: GPL-2.0-only
// The first messages to the video decoder's program once it says "ready": "start" with the layout of compressed pictures, and "which
// version are you". Messages are a header and packets of 32 bytes plus a value (Linux iris_hfi_gen2_packet.c, iris_hfi_queue.c;
// UniXNU/QcomIris IrisHfi.c and IrisSystem.c). They go through the queues that A14VideoBoot.h made; nothing here touches a register.
#pragma once
#include <stdint.h>
#include <string.h>
#include "A14VideoBoot.h"

namespace a14 {

struct VideoTalk {
    using Q = VideoQueues;
    static constexpr uint32_t kHeader = 32, kPacket = 32, kMost = 1024;         // no message here is longer than kMost
    static constexpr uint32_t kStart = 0x01000001, kVersion = 0x03000001;       // HFI_CMD_INIT, HFI_PROP_IMAGE_VERSION
    static constexpr uint32_t kWantsAnswer = 2 | 1, kKeep = 4, kGet = 8;        // host flags
    static constexpr uint32_t kGood = 1, kBroken = 8;                           // the program's flags: success, system error

    static uint8_t *header(uint8_t *memory, uint32_t i) { return memory + Q::kFirstHeader + Q::kHeader * i; }
    static uint8_t *queue(uint8_t *memory, uint32_t i) { return memory + Q::kTable + i * Q::kQueueBytes; }

    // A message under construction in `to` (kMost bytes).
    static void begin(uint8_t *to, uint32_t number) {
        memset(to, 0, kHeader);
        Q::put(to, kHeader);
        Q::put(to + 8, number);
    }
    static bool add(uint8_t *to, uint32_t type, uint32_t flags, uint32_t kind, uint32_t number, const uint32_t *value) {
        const uint32_t at = Q::get(to), bytes = kPacket + (value ? 4 : 0);
        if (at + bytes > kMost) return false;
        memset(to + at, 0, bytes);
        Q::put(to + at, bytes);
        Q::put(to + at + 4, type);
        Q::put(to + at + 8, flags);
        Q::put(to + at + 12, kind);                                             // 0 no value, 1 a 32-bit number
        Q::put(to + at + 20, number);
        if (value) Q::put(to + at + 32, *value);
        Q::put(to, at + bytes);
        Q::put(to + 28, Q::get(to + 28) + 1);
        return true;
    }
    // "Start": this processor's kind, then how compressed pictures are laid out in memory on this chip family (Linux's values for
    // SM8550, which UniXNU/QcomIris uses: 8 channels, 32-byte access, highest bank bit 16, swizzle levels 2 and 3, bank spreading).
    static uint32_t start(uint8_t *to) {
        begin(to, 1);
        uint32_t v = 1, n = 1;
        add(to, kStart, kWantsAnswer | kKeep, 1, n++, &v);
        static constexpr uint32_t layout[7] = {8, 32, 16, 0, 1, 1, 1};
        for (uint32_t i = 0; i < 7; ++i) add(to, 0x03000003 + i, 0, 1, n++, &layout[i]);
        return Q::get(to);
    }
    static uint32_t version(uint8_t *to) {
        begin(to, 2);
        add(to, kVersion, kWantsAnswer | kGet, 0, 9, nullptr);
        return Q::get(to);
    }

    // Puts a message into the command queue. False without room, or with a queue whose marks make no sense.
    static bool send(uint8_t *memory, const uint8_t *message, uint32_t bytes) {
        uint8_t *h = header(memory, 0), *q = queue(memory, 0);
        const uint32_t write = Q::get(h + 52) * 4, read = Q::get(h + 48) * 4;
        if (!bytes || (bytes & 3) || write >= Q::kQueueBytes || read >= Q::kQueueBytes) return false;
        const uint32_t room = write < read ? read - write : Q::kQueueBytes - (write - read);
        if (room <= bytes) return false;
        Q::put(h + 36, 0);
        const uint32_t first = bytes < Q::kQueueBytes - write ? bytes : Q::kQueueBytes - write;
        memcpy(q + write, message, first);
        memcpy(q, message + first, bytes - first);
        Q::put(h + 52, (write + bytes) % Q::kQueueBytes / 4);
        return true;
    }
    // Takes one message from queue i (1 answers, 2 debug text): its bytes, 0 for none, -1 for one that is too long or makes no
    // sense (then everything in the queue is dropped, as Linux does).
    static int take(uint8_t *memory, uint32_t i, uint8_t *to, uint32_t capacity) {
        uint8_t *h = header(memory, i), *q = queue(memory, i);
        const uint32_t write = Q::get(h + 52) * 4, read = Q::get(h + 48) * 4;
        Q::put(h + 32, i == 1 ? 1 : 0);
        if (read == write) return 0;
        if (read >= Q::kQueueBytes || write >= Q::kQueueBytes) return -1;
        const uint32_t bytes = Q::get(q + read);
        if (bytes < 4 || (bytes & 3) || bytes > capacity) {
            Q::put(h + 48, write / 4);
            return -1;
        }
        const uint32_t first = bytes < Q::kQueueBytes - read ? bytes : Q::kQueueBytes - read;
        memcpy(to, q + read, first);
        memcpy(to + first, q, bytes - first);
        Q::put(h + 48, (read + bytes) % Q::kQueueBytes / 4);
        return int(bytes);
    }

    struct Heard {
        uint32_t packets = 0, started = 0, refused = 0, error = 0, other = 0;   // error: the type of a packet that reports one
        char version[64] = {};
    };
    // Reads one answer. False when its sizes do not fit together; what was read until there stays.
    static bool hear(const uint8_t *message, uint32_t bytes, Heard &heard) {
        if (bytes < kHeader || Q::get(message) > bytes) return false;
        const uint32_t end = Q::get(message), count = Q::get(message + 28);
        uint32_t at = kHeader;
        for (uint32_t i = 0; i < count; ++i) {
            if (at + kPacket > end) return false;
            const uint32_t size = Q::get(message + at), type = Q::get(message + at + 4), flags = Q::get(message + at + 8);
            if (size < kPacket || (size & 3) || at + size > end) return false;
            ++heard.packets;
            if ((flags & kBroken) || type >> 24 == 5) heard.error = type;
            else if (type == kStart) ++(flags & kGood ? heard.started : heard.refused);
            else if (type == kVersion) {
                // Text with zero bytes between its parts; they are shown as spaces.
                const uint32_t text = size - kPacket < sizeof heard.version - 1 ? size - kPacket : sizeof heard.version - 1;
                for (uint32_t c = 0; c < text; ++c) {
                    const char letter = char(message[at + kPacket + c]);
                    heard.version[c] = letter >= ' ' && letter < 127 ? letter : ' ';
                }
                heard.version[text] = 0;
                for (uint32_t c = text; c && heard.version[c - 1] == ' '; --c) heard.version[c - 1] = 0;
            } else heard.other = type;
            at += size;
        }
        return true;
    }
};

// Sends one message and waits up to `ms` for answers. Io: write(reg, value), delay(us). Returns how many answers were taken, -1 when
// the message did not go into the queue, -2 for an answer that could not be read.
template <class Io> int videoSay(Io &io, uint8_t *memory, const uint8_t *message, uint32_t bytes, VideoTalk::Heard &heard, unsigned ms)
{
    if (!VideoTalk::send(memory, message, bytes)) return -1;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");                        // the message is in memory before the program is told
#endif
    io.write(0xa0150, 1);                                           // CPU_IC_SOFTINT: "look at your queue"
    uint8_t answer[VideoTalk::kMost];
    int taken = 0;
    for (unsigned waited = 0, quiet = 0; waited < ms * 10 && quiet < 300; ++waited) {
        const int got = VideoTalk::take(memory, 1, answer, sizeof answer);
        if (got < 0) return -2;
        if (!got) {
            if (taken) ++quiet;                                     // 30 ms without another answer ends it
            io.delay(100);
            continue;
        }
        io.write(0xa001c, 1);                                       // CPU_CS_A2HSOFTINTCLR: its interrupt to us is seen
        if (!VideoTalk::hear(answer, uint32_t(got), heard)) return -2;
        ++taken;
        quiet = 0;
    }
    return taken;
}

}  // namespace a14
