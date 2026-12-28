// SPDX-License-Identifier: GPL-2.0-only
// The first words between this processor and the video decoder's own: the memory they share (three queues and a table that describes
// them, after Linux iris_hfi_queue.c and UniXNU/QcomIris IrisHfi.c), and the registers that tell the decoder's program where it is and
// to go on (Linux iris_vpu_common.c, iris_vpu_boot_firmware). Only registers of the decoder's CPU block (0xa0000) and one of its wrapper
// (0xb0088) are written, never its WRAPPER_TZ block (0xc0000).
#pragma once
#include <stdint.h>
#include <string.h>

namespace a14 {

// Where the decoder sees the memory it shares with this processor: the first address above the ranges that the secure firmware
// is told to protect (A14VideoFiles.h, protect(): 0 to 0x25800000). In a14-usb-71v the program answered 4, Linux's "invalid setting
// for uc_region", to an address inside them.
constexpr uint32_t kVideoSharedAt = 0x25800000;

struct VideoQueues {
    static constexpr uint32_t kQueues = 3, kQueueBytes = 1u << 20, kTable = 456, kHeader = 56, kFirstHeader = kTable - kQueues * kHeader;
    static constexpr uint32_t kBytes = (kTable + kQueues * kQueueBytes + 4095) & ~4095u;    // the table and the queues
    static constexpr uint32_t kNoteBytes = 4096;                                            // where the program leaves a last word
    static constexpr uint32_t kAll = kBytes + kNoteBytes;
    static constexpr uint32_t kRegion = (kAll + 0xfffff) & ~0xfffffu;                       // what the program is told, in whole MiB

    static void put(uint8_t *to, uint32_t value) { memcpy(to, &value, 4); }
    static uint32_t get(const uint8_t *from) { uint32_t v; memcpy(&v, from, 4); return v; }
    // Fills the table at `memory`, which the decoder sees at `address`. Queue 0 takes commands, 1 gives answers, 2 debug text.
    static void make(uint8_t *memory, uint32_t address) {
        memset(memory, 0, kTable);
        put(memory + 4, kTable);
        put(memory + 8, kFirstHeader);
        put(memory + 12, kHeader);
        put(memory + 16, kQueues);
        put(memory + 20, kQueues);
        memcpy(memory + 32, "iris-hfi-queues", 16);
        for (uint32_t i = 0; i < kQueues; ++i) {
            uint8_t *h = memory + kFirstHeader + kHeader * i;
            put(h, 1);                                      // in use
            put(h + 4, address + kTable + i * kQueueBytes);
            put(h + 8, i | 0x0101u << 16);                  // which queue, and the kind of header
            put(h + 12, kQueueBytes / 4);
            put(h + 24, 1);                                 // tell me from one word on, both ways
            put(h + 28, 1);
            put(h + 32, i == 2 ? 0 : 1);                    // no interrupt for debug text
        }
        put(memory + kBytes, kNoteBytes);
    }
    // How far the decoder has written into queue i, in words.
    static uint32_t written(const uint8_t *memory, uint32_t i) { return get(memory + kFirstHeader + kHeader * i + 52); }
};

// Io: read(reg), write(reg, value) on the decoder's registers, delay(us). Returns the decoder's answer (CTRL_STATUS): 0 none in
// 100 ms; bit 0 set and bits 1 to 7 clear is "ready"; bits 1 to 7 equal to 4 is "I do not like the shared memory".
template <class Io> uint32_t videoBoot(Io &io, uint32_t address)
{
    io.write(0xb0088, 0);                                           // Linux's preset
    io.write(0xa0064, address);                                     // UC_REGION_ADDR
    io.write(0xa0068, VideoQueues::kRegion);                        // UC_REGION_SIZE
    io.write(0xa0054, address);                                     // QTBL_ADDR
    io.write(0xa0050, 1);                                           // QTBL_INFO: there is a table
    io.write(0xa005c, address + VideoQueues::kBytes + 1);           // SFR_ADDR, with Linux's 1 for the kind of processor
    io.write(0xa0048, 1);                                           // CTRL_INIT
    io.write(0xa0058, 1);                                           // CPU_CS_SCIACMDARG3
    uint32_t status = 0;
    for (unsigned tries = 0; tries < 1000; ++tries) {
        status = io.read(0xa004c);
        if (status == ~0u) status = 0;
        if (status) break;
        io.delay(100);
    }
    if (status && (status & 0xfe) != 4) {
        io.write(0xa0148, 1);                                       // CPU_CS_H2XSOFTINTEN: it may be interrupted
        io.write(0xa0168, 0);                                       // CPU_CS_X2RPMH
    }
    return status;
}
inline bool videoReady(uint32_t status) { return (status & 1) && !(status & 0xfe); }

}  // namespace a14
