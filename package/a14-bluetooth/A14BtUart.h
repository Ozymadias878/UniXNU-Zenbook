// SPDX-License-Identifier: GPL-2.0-only
// A Qualcomm GENI serial engine as the Bluetooth chip's UART, through the engine's own FIFOs: no DMA, so no memory that a device may write
// and nothing to set up in the SMMU. No kernel dependency: Io supplies read(reg), write(reg, value), delay(us), lock() and unlock(), so
// tests/a14-bluetooth.cpp runs the same code against a model. Register use follows Linux qcom_geni_serial.c and qcom-geni-se.c.
// service() is the interrupt handler, which any thread may call as well; the rest belongs to one thread. The lock makes them take turns.
#pragma once
#include <stdint.h>
#include <string.h>

namespace a14 {

template <class Io> class BtUart {
public:
    enum : uint32_t {
        ForceDefault = 0x20, OutputCtrl = 0x24, CgcCtrl = 0x28, Status = 0x40, TxClock = 0x48, RxClock = 0x4c, IfDisable = 0x64, FwRevision = 0x68,
        ClkSel = 0x7c, Loopback = 0x22c, ByteGran = 0x254, DmaMode = 0x258, TxConfig = 0x25c, TxPack0 = 0x260, TxPack1 = 0x264, TxWord = 0x268,
        TxStop = 0x26c, TxLength = 0x270, RxConfig = 0x280, RxPack0 = 0x284, RxPack1 = 0x288, RxWord = 0x28c, RxStale = 0x294, TxParity = 0x2a4,
        RxParity = 0x2a8, ManualRfr = 0x2ac, TxCommand = 0x600, TxControl = 0x604, TxIrq = 0x610, TxIrqEn = 0x614, TxIrqClear = 0x618,
        RxCommand = 0x630, RxControl = 0x634, RxIrq = 0x640, RxIrqEn = 0x644, RxIrqClear = 0x648, TxFifo = 0x700, RxFifo = 0x780,
        TxFifoStatus = 0x800, RxFifoStatus = 0x804, TxWatermark = 0x80c, RxWatermark = 0x810, RxRfrMark = 0x814, GsiEventEn = 0xe18,
        IrqEn = 0xe1c, HwParam0 = 0xe24, HwParam1 = 0xe28, DmaGeneral = 0xe30,
    };
    enum : uint32_t {
        TxActive = 1u << 0, RxActive = 1u << 12, Done = 1u << 0, CommandErrors = 0xe, CancelDone = 1u << 4, AbortDone = 1u << 5,
        LineErrors = 3u << 9 | 3u << 11 | 3u << 24, RxMark = 1u << 26, RxLast = 1u << 27, TxMark = 1u << 30,
        Cancel = 1u << 2, Abort = 1u << 1, Start = 1u << 27, OpenRfr = 1u << 7, RfrOff = 1u << 31 | 2, IgnoreCts = 1u << 1,
    };
    static constexpr uint32_t kRing = 8192, kMostTx = 1024;     // the ring's size is a power of two

    // What happened, for the log.
    uint32_t firmware = 0, disabled = 0, txDepth = 0, rxDepth = 0, interrupts = 0, lineErrors = 0, pauses = 0, lastTxIrq = 0, lastRxIrq = 0;
    uint64_t sent = 0, received = 0;

    explicit BtUart(Io &i) : io(i) {}

    // The engine must be clocked and idle. False when the boot firmware gave it another job than a UART, or no FIFO.
    bool init() {
        firmware = io.read(FwRevision);
        disabled = io.read(IfDisable);
        if ((firmware >> 8 & 0xff) != 2 || (disabled & 1) || !halt()) return false;
        txDepth = io.read(HwParam0) >> 16 & 0xff;
        rxDepth = io.read(HwParam1) >> 16 & 0xff;
        if (txDepth < 8 || rxDepth < 8) return false;
        io.write(IrqEn, 0);
        io.write(GsiEventEn, 0);
        io.write(TxIrqEn, 0);
        io.write(RxIrqEn, 0);
        io.write(CgcCtrl, io.read(CgcCtrl) | 0x7f);
        io.write(DmaGeneral, io.read(DmaGeneral) | 0xf);
        io.write(OutputCtrl, 0x7f);
        io.write(ForceDefault, 1);
        io.write(DmaMode, io.read(DmaMode) & ~1u);
        // Four bytes in each word to send, the first one lowest. One byte in each word received: the end of a burst then never leaves a
        // word that is only partly there, which a late reader could not tell from a whole one.
        io.write(TxPack0, 0x4380e);
        io.write(TxPack1, 0xc3e0e);
        io.write(RxPack0, 0xf);
        io.write(RxPack1, 0);
        io.write(ByteGran, 0);
        // 8 bits, no parity, one stop bit
        static constexpr uint32_t kZero[] = {TxStop, TxParity, RxParity, TxConfig, RxConfig, Loopback};
        for (uint32_t reg : kZero) io.write(reg, 0);
        io.write(TxWord, 8);
        io.write(RxWord, 8);
        io.write(RxStale, 160);     // 16 characters without a new one end a burst
        io.write(TxWatermark, 0);
        io.write(RxWatermark, rxDepth / 4);
        io.write(RxRfrMark, rxDepth - 2);   // here the engine itself asks the chip to pause
        io.write(ManualRfr, RfrOff);
        clear();
        head = tail = 0;
        txBytes = txDone = 0;
        sending = running = paused = failed = false;
        flow = true;
        baud = 0;
        return true;
    }
    // The engine samples 16 times a bit. Only while stopped.
    bool rate(uint32_t bits, uint32_t sourceHz) {
        const uint64_t target = uint64_t(bits) * 16, divider = target ? (sourceHz + target / 2) / target : 0;
        if (running || !divider || divider > 4095) return false;
        const uint64_t actual = sourceHz / divider, off = actual > target ? actual - target : target - actual;
        if (off * 100 > target) return false;
        io.write(ClkSel, 0);
        io.write(TxClock, uint32_t(divider) << 4 | 1);
        io.write(RxClock, uint32_t(divider) << 4 | 1);
        baud = bits;
        return true;
    }
    bool start() {
        io.lock();
        const bool go = !running && !failed && baud;
        if (go) {
            clear();
            running = true;
            io.write(TxIrqEn, Done | CommandErrors | TxMark);
            io.write(RxIrqEn, RxMark | RxLast | CommandErrors | LineErrors);
            io.write(RxCommand, Start | OpenRfr);
            readiness();
            io.write(IrqEn, 0xc);   // the engine's two halves, not DMA
        }
        io.unlock();
        return go;
    }
    // Ends receiving, as a change of speed needs. What has arrived stays in the ring. Everything must be sent.
    bool stop() {
        io.lock();
        bool ended = true;
        if (running) {
            io.write(ManualRfr, RfrOff);
            io.write(IrqEn, 0);
            ended = !sending && halt();
            drain();
            clear();
            running = false;
            if (!ended) failed = true;
        }
        io.unlock();
        return ended;
    }
    // For a chip that is off or gone: whatever the engine was doing ends.
    bool reset() {
        io.lock();
        io.write(ManualRfr, RfrOff);
        io.write(IrqEn, 0);
        io.write(TxWatermark, 0);
        const bool ended = halt();
        clear();
        head = tail = 0;
        txBytes = txDone = 0;
        sending = running = failed = false;
        io.unlock();
        return ended;
    }
    // Without flow control the engine sends whatever the chip says, and tells the chip to wait.
    void setFlow(bool on) {
        io.lock();
        flow = on;
        io.write(TxConfig, on ? 0u : uint32_t(IgnoreCts));
        readiness();
        io.unlock();
    }
    bool broken() const { return failed; }
    bool active() const { return running; }
    bool drained() {
        io.lock();
        const bool empty = !sending && !(io.read(Status) & TxActive);
        io.unlock();
        return empty;
    }
    // Takes everything or nothing of up to kMostTx bytes, one write at a time.
    uint32_t write(const uint8_t *bytes, uint32_t length) {
        if (!length) return 0;
        if (length > kMostTx) length = kMostTx;
        io.lock();
        if (!running || failed || sending || (io.read(Status) & TxActive)) length = 0;
        if (length) {
            memcpy(txBuffer, bytes, length);
            txBytes = length;
            txDone = 0;
            sending = true;
            io.write(TxLength, length);
            io.write(TxCommand, Start);
            fill();
        }
        io.unlock();
        return length;
    }
    // The bytes received so far that lie in one piece. taken() gives their room back.
    uint32_t peek(const uint8_t **bytes) const {
        const uint32_t at = tail & (kRing - 1), have = __atomic_load_n(&head, __ATOMIC_ACQUIRE) - tail;
        *bytes = ring + at;
        return have < kRing - at ? have : kRing - at;
    }
    void taken(uint32_t count) {
        io.lock();
        tail += count;
        if (paused && head - tail < kRing / 2) {
            drain();
            readiness();
            if (running) io.write(RxIrqEn, RxMark | RxLast | CommandErrors | LineErrors);
        }
        io.unlock();
    }
    // Answers whether there is anything new for the thread. handled tells an interrupt of this engine from one that was not.
    bool service(bool *handled = nullptr) {
        io.lock();
        bool news = false;
        uint32_t tx = 0, rx = 0;
        if (running) {
            tx = io.read(TxIrq);
            rx = io.read(RxIrq);
            // Cleared first: what comes in from now on asks again.
            if (tx) io.write(TxIrqClear, tx);
            if (rx) io.write(RxIrqClear, rx);
            if (tx || rx) {
                ++interrupts;
                lastTxIrq = tx;
                lastRxIrq = rx;
            }
            if (rx & LineErrors) ++lineErrors;      // the byte is lost or wrong; the protocol above notices
            news = drain();
            if ((tx | rx) & CommandErrors) {
                failed = news = true;
                io.write(IrqEn, 0);
                io.write(ManualRfr, RfrOff);
            } else if (sending) {
                if (tx & TxMark) fill();
                if ((tx & Done) && txDone == txBytes) {
                    sending = false;
                    sent += txBytes;
                    news = true;
                }
            }
        }
        io.unlock();
        if (handled) *handled = tx || rx;
        return news;
    }

private:
    Io &io;
    uint32_t head = 0, tail = 0, txBytes = 0, txDone = 0, baud = 0;
    bool sending = false, running = false, paused = false, failed = false, flow = true;
    uint8_t txBuffer[kMostTx];
    uint8_t ring[kRing];

    void clear() {
        io.write(TxIrqClear, ~0u);
        io.write(RxIrqClear, ~0u);
    }
    void readiness() { io.write(ManualRfr, flow && running && !paused ? 0u : uint32_t(RfrOff)); }
    void fill() {
        const uint32_t used = io.read(TxFifoStatus) & 0x0fffffffu;
        for (uint32_t room = used < txDepth ? txDepth - used : 0; room && txDone < txBytes; --room) {
            uint32_t word = 0;
            for (unsigned k = 0; k < 4 && txDone < txBytes; ++k) word |= uint32_t(txBuffer[txDone++]) << (8 * k);
            io.write(TxFifo, word);
        }
        io.write(TxWatermark, txDone < txBytes ? txDepth / 2 : 0);
    }
    // Bytes that find no room in the ring stay in the engine, which then makes the chip wait.
    bool drain() {
        bool any = false;
        while (const uint32_t words = io.read(RxFifoStatus) & 0x01ffffffu) {
            uint32_t room = kRing - (head - tail);
            if (!room) {
                if (!paused) ++pauses;
                paused = true;
                readiness();
                io.write(RxIrqEn, CommandErrors);   // or a full FIFO would ask without end
                return any;
            }
            for (uint32_t n = words < room ? words : room; n; --n) {
                ring[head & (kRing - 1)] = uint8_t(io.read(RxFifo));
                __atomic_store_n(&head, head + 1, __ATOMIC_RELEASE);
                ++received;
            }
            any = true;
        }
        paused = false;
        return any;
    }
    bool idle(uint32_t mask) {
        for (unsigned i = 0; i < 100; ++i) {
            if (!(io.read(Status) & mask)) return true;
            io.delay(10);
        }
        return false;
    }
    bool halt() {
        if (!(io.read(Status) & (TxActive | RxActive))) return true;
        if (io.read(Status) & RxActive) io.write(RxControl, Cancel);
        if (io.read(Status) & TxActive) io.write(TxControl, Cancel);
        if (idle(TxActive | RxActive)) return true;
        if (io.read(Status) & RxActive) io.write(RxControl, Abort);
        if (io.read(Status) & TxActive) io.write(TxControl, Abort);
        return idle(TxActive | RxActive);
    }
};

}  // namespace a14
