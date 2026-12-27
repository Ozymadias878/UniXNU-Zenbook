// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID over I2C on a Qualcomm GENI serial engine, polled, for the A14's keyboard and touchpad. No kernel dependency: Io supplies
// read(reg), write(reg, value), delay(us) and sleep(ms), so tests/a14-input.cpp runs the same code against a model.
// Register use follows Linux i2c-qcom-geni.c, qcom-geni-se.c and i2c-hid-core.c and UniXNU-sheng's GeniI2c.c (no code copied).
#pragma once
#include <stdint.h>
#include <string.h>

namespace a14 {

enum : uint32_t {
    GeniForceDefault = 0x20, GeniOutputCtrl = 0x24, GeniCgcCtrl = 0x28, GeniClkCfg = 0x48, GeniIfDisable = 0x64,
    GeniFwRevision = 0x68, GeniClkSel = 0x7c, GeniByteGran = 0x254, GeniDmaMode = 0x258, GeniTxPack0 = 0x260,
    GeniTxPack1 = 0x264, GeniTxLen = 0x26c, GeniRxLen = 0x270, GeniSclCounters = 0x278, GeniRxPack0 = 0x284,
    GeniRxPack1 = 0x288, GeniCmd0 = 0x600, GeniCmdCtrl = 0x604, GeniIrqStatus = 0x610, GeniIrqEn = 0x614,
    GeniIrqClear = 0x618, GeniTxFifo = 0x700, GeniRxFifo = 0x780, GeniTxFifoStatus = 0x800, GeniRxFifoStatus = 0x804,
    GeniTxWatermark = 0x80c, GeniRxWatermark = 0x810, GeniRxRfr = 0x814, GeniGsiEventEn = 0xe18, GeniSeIrqEn = 0xe1c,
    GeniHwParam0 = 0xe24, GeniHwParam1 = 0xe28, GeniDmaGeneralCfg = 0xe30,
};
enum : uint32_t {
    IrqDone = 1u << 0, IrqCancel = 1u << 4, IrqAbort = 1u << 5, IrqRxWatermark = 1u << 26, IrqRxLast = 1u << 27,
    IrqTxWatermark = 1u << 30,
    // Overrun, illegal command, command failure, and the I2C NACK, bus and arbitration errors.
    IrqErrors = 0xeu | 0x3fu << 9,
};

template <class Io> class GeniI2c {
    Io &io;
    uint32_t txDepth = 16, rxDepth = 16;

    // Drops into the buffer what fits; the rest of a longer transfer is discarded.
    void drain(uint8_t *rx, uint32_t length, uint32_t &done) {
        for (uint32_t words = io.read(GeniRxFifoStatus) & 0x1ffffffu; words; --words) {
            const uint32_t word = io.read(GeniRxFifo);
            for (unsigned k = 0; k < 4 && done < length; ++k) rx[done++] = uint8_t(word >> (8 * k));
        }
    }
    void clearStatus() { io.write(GeniIrqClear, ~0u); }
    bool waitFor(uint32_t bit) {
        for (unsigned i = 0; i < 100; ++i) {
            if (io.read(GeniIrqStatus) & bit) return true;
            io.delay(100);
        }
        return false;
    }
    // Ends a command that stopped answering, as the engine documents: cancel, then abort.
    void recover() {
        io.write(GeniTxWatermark, 0);
        clearStatus();
        io.write(GeniCmdCtrl, 1u << 2);
        if (!waitFor(IrqCancel)) {
            io.write(GeniCmdCtrl, 1u << 1);
            (void)waitFor(IrqAbort);
        }
        uint32_t none = 0;
        drain(nullptr, 0, none);
        clearStatus();
    }
    // One command. tx and rx are exclusive.
    bool command(uint32_t opcode, uint8_t address, bool hold, const uint8_t *tx, uint8_t *rx, uint32_t length) {
        clearStatus();
        io.write(opcode == 1 ? GeniTxLen : GeniRxLen, length);
        io.write(GeniCmd0, opcode << 27 | uint32_t(address) << 9 | (hold ? 1u << 2 : 0u));
        uint32_t done = 0;
        if (tx) io.write(GeniTxWatermark, 1);
        // 9 clocks a byte at 400 kHz is 23 us. Allow the device 100 ms of clock stretching on top.
        const uint32_t limit = 100000u + length * 50u;
        for (uint32_t waited = 0; waited < limit;) {
            const uint32_t status = io.read(GeniIrqStatus);
            if (status) io.write(GeniIrqClear, status);
            lastStatus = status;
            if (status & IrqErrors) {
                // A NACK ends the command by itself, but its CMD_DONE can come later.
                if (!(status & IrqDone)) (void)waitFor(IrqDone);
                io.write(GeniTxWatermark, 0);
                uint32_t none = 0;
                drain(nullptr, 0, none);
                clearStatus();
                ++failures;
                return false;
            }
            if (tx && done < length && (status & IrqTxWatermark)) {
                const uint32_t used = io.read(GeniTxFifoStatus) & 0x0fffffffu;
                for (uint32_t room = used < txDepth ? txDepth - used : 0; room && done < length; --room) {
                    uint32_t word = 0;
                    for (unsigned k = 0; k < 4 && done < length; ++k) word |= uint32_t(tx[done++]) << (8 * k);
                    io.write(GeniTxFifo, word);
                }
                if (done == length) io.write(GeniTxWatermark, 0);
            }
            if (rx) drain(rx, length, done);
            if (status & IrqDone) {
                if (rx) drain(rx, length, done);
                if (done == length) return true;
                ++failures;
                recover();
                return false;
            }
            // The receive watermark makes the engine hold the clock when its FIFO is full, so a late poll loses nothing.
            if (waited < 400) { io.delay(40); waited += 40; }
            else { io.sleep(1); waited += 1000; }
        }
        ++timeouts;
        recover();
        return false;
    }

public:
    uint32_t firmware = 0, disabled = 0, lastStatus = 0, failures = 0, timeouts = 0;
    explicit GeniI2c(Io &i) : io(i) {}

    // The boot firmware loads the I2C protocol into the engine. The source clock is the 19.2 MHz crystal. 400 kHz.
    bool init() {
        firmware = io.read(GeniFwRevision);
        disabled = io.read(GeniIfDisable);
        if ((firmware >> 8 & 0xff) != 3 || (disabled & 1)) return false;
        io.write(GeniGsiEventEn, 0);
        clearStatus();
        io.write(GeniCgcCtrl, io.read(GeniCgcCtrl) | 0x7f);
        io.write(GeniDmaGeneralCfg, io.read(GeniDmaGeneralCfg) | 0xf);
        io.write(GeniOutputCtrl, 0x7f);
        io.write(GeniForceDefault, 1);
        io.write(GeniDmaMode, io.read(GeniDmaMode) & ~1u);
        const uint32_t tx = io.read(GeniHwParam0) >> 16 & 0x3f, rx = io.read(GeniHwParam1) >> 16 & 0x3f;
        if (tx) txDepth = tx;
        if (rx > 1) rxDepth = rx;
        io.write(GeniClkSel, 0);
        io.write(GeniClkCfg, 2u << 4 | 1u);
        io.write(GeniSclCounters, 5u << 20 | 11u << 10 | 22u);
        // Four 8-bit words in each FIFO word, first byte lowest.
        io.write(GeniTxPack0, 0x7f8fe); io.write(GeniTxPack1, 0xffefe);
        io.write(GeniRxPack0, 0x7f8fe); io.write(GeniRxPack1, 0xffefe);
        io.write(GeniByteGran, 0);
        io.write(GeniTxWatermark, 0);
        io.write(GeniRxWatermark, rxDepth - 1);
        io.write(GeniRxRfr, rxDepth > 2 ? rxDepth - 2 : 1);
        io.write(GeniIrqEn, IrqDone | IrqErrors | IrqCancel | IrqAbort | IrqTxWatermark | IrqRxWatermark | IrqRxLast);
        return true;
    }
    bool write(uint8_t address, const uint8_t *tx, uint32_t length) { return command(1, address, false, tx, nullptr, length); }
    bool read(uint8_t address, uint8_t *rx, uint32_t length) { return command(2, address, false, nullptr, rx, length); }
    bool writeRead(uint8_t address, const uint8_t *tx, uint32_t txLength, uint8_t *rx, uint32_t rxLength) {
        return command(1, address, true, tx, nullptr, txLength) && command(2, address, false, nullptr, rx, rxLength);
    }
};

struct HidDescriptor {
    uint16_t length, version, reportLength, reportRegister, inputRegister, maxInput, outputRegister, maxOutput,
             commandRegister, dataRegister, vendor, product, productVersion;
};

constexpr uint32_t kMaxReportDescriptor = 4096, kMaxInput = 256;

template <class Io> class HidI2c {
    GeniI2c<Io> &bus;
    const uint8_t address;
    bool command(uint8_t low, uint8_t opcode) {
        const uint8_t bytes[4] = {uint8_t(hid.commandRegister), uint8_t(hid.commandRegister >> 8), low, opcode};
        return bus.write(address, bytes, sizeof bytes);
    }
public:
    HidDescriptor hid = {};
    HidI2c(GeniI2c<Io> &b, uint8_t a) : bus(b), address(a) {}

    bool fetch(uint16_t descriptorRegister) {
        const uint8_t reg[2] = {uint8_t(descriptorRegister), uint8_t(descriptorRegister >> 8)};
        uint8_t raw[30] = {};
        if (!bus.writeRead(address, reg, 2, raw, sizeof raw)) return false;
        uint16_t words[13];
        for (unsigned i = 0; i < 13; ++i) words[i] = uint16_t(raw[2 * i] | raw[2 * i + 1] << 8);
        static_assert(sizeof words == sizeof hid, "HID descriptor words");
        memcpy(&hid, words, sizeof hid);
        return hid.length == 30 && hid.version == 0x0100 && hid.reportLength && hid.reportLength <= kMaxReportDescriptor &&
               hid.maxInput > 2 && hid.maxInput <= kMaxInput;
    }
    bool powerOn() { return command(0, 0x08); }
    // Feature reports with an ID below 15. count is without the ID, at most 16.
    bool setFeature(uint8_t id, const uint8_t *data, uint32_t count) {
        uint8_t bytes[9 + 16] = {uint8_t(hid.commandRegister), uint8_t(hid.commandRegister >> 8), uint8_t(3 << 4 | id), 3,
                                 uint8_t(hid.dataRegister), uint8_t(hid.dataRegister >> 8), uint8_t(count + 3), 0, id};
        if (!id || id > 14 || !count || count > 16) return false;
        memcpy(bytes + 9, data, count);
        return bus.write(address, bytes, 9 + count);
    }
    // The same for an ID from 15 on, which goes into a byte of its own.
    static constexpr uint32_t kMostHigh = 63;
    bool setHighFeature(uint8_t id, const uint8_t *data, uint32_t count) {
        uint8_t bytes[10 + kMostHigh] = {uint8_t(hid.commandRegister), uint8_t(hid.commandRegister >> 8), 3 << 4 | 15, 3, id,
                                  uint8_t(hid.dataRegister), uint8_t(hid.dataRegister >> 8), uint8_t(count + 3), 0, id};
        if (id < 15 || !count || count > kMostHigh) return false;
        memcpy(bytes + 10, data, count);
        return bus.write(address, bytes, 10 + count);
    }
    bool getHighFeature(uint8_t id, uint8_t *data, uint32_t count) {
        const uint8_t ask[7] = {uint8_t(hid.commandRegister), uint8_t(hid.commandRegister >> 8), 3 << 4 | 15, 2, id,
                                uint8_t(hid.dataRegister), uint8_t(hid.dataRegister >> 8)};
        uint8_t bytes[3 + kMostHigh] = {};
        if (id < 15 || !count || count > kMostHigh || !bus.writeRead(address, ask, sizeof ask, bytes, 3 + count)) return false;
        if (bytes[2] != id) return false;
        memcpy(data, bytes + 3, count);
        return true;
    }
    bool getFeature(uint8_t id, uint8_t *data, uint32_t count) {
        const uint8_t ask[6] = {uint8_t(hid.commandRegister), uint8_t(hid.commandRegister >> 8), uint8_t(3 << 4 | id), 2,
                                uint8_t(hid.dataRegister), uint8_t(hid.dataRegister >> 8)};
        uint8_t bytes[3 + 16];
        if (!id || id > 14 || !count || count > 16 || !bus.writeRead(address, ask, sizeof ask, bytes, 3 + count)) return false;
        if (bytes[0] != count + 3 || bytes[1] || bytes[2] != id) return false;
        memcpy(data, bytes + 3, count);
        return true;
    }
    bool reset() { return command(0, 0x01); }
    bool reportDescriptor(uint8_t *out) {
        const uint8_t reg[2] = {uint8_t(hid.reportRegister), uint8_t(hid.reportRegister >> 8)};
        return bus.writeRead(address, reg, 2, out, hid.reportLength);
    }
    // Reads one input report. Returns the report's bytes (its ID first, when the device uses IDs), 0 for an empty one (the
    // answer to a reset) and -1 on failure. buffer holds kMaxInput bytes; the report starts at buffer + 2.
    int input(uint8_t *buffer) {
        if (!bus.read(address, buffer, hid.maxInput)) return -1;
        const uint32_t size = uint32_t(buffer[0]) | uint32_t(buffer[1]) << 8;
        if (!size) return 0;
        return size > 2 && size <= hid.maxInput ? int(size - 2) : -1;
    }
};

}  // namespace a14
