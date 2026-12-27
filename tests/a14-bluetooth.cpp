// SPDX-License-Identifier: GPL-2.0-only
// Host test of package/a14-bluetooth: the UART's engine against a model of its registers, with a wire that has a speed, FIFOs that run
// full and a chip at the other end; and the clock's settings. With A14_BT_START, tests/a14-bluetooth-start.py adds the driver module and the
// real firmware files, and the whole start of the chip runs through the engine.
#include "A14BtClock.h"
#include "A14BtUart.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>
#ifdef A14_BT_START
#include "qbt.h"
#endif
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

// The engine, by the registers of Linux qcom-geni-se.h. Time passes in step(), in nanoseconds.
struct Engine {
    using R = a14::BtUart<Engine>;
    std::map<uint32_t, uint32_t> regs{{R::FwRevision, 0x200}, {R::HwParam0, 16u << 16}, {R::HwParam1, 16u << 16}};
    std::deque<uint32_t> txFifo;
    std::deque<uint8_t> rxFifo, wire;       // wire: what the chip still has to say
    std::vector<uint8_t> said;              // what reached the chip
    std::function<void(uint8_t)> chip;
    uint32_t txIrq = 0, rxIrq = 0, txLeft = 0, inWord = 0, lost = 0, hz = 48000000, chipBaud = 115200;
    uint64_t now = 0, nextTx = 0, nextRx = 0, quietAt = 0, held = 0;
    bool txActive = false, rxActive = false, chipReady = true, locked = false, stuck = false;

    uint32_t baud() { return hz / (regs[R::TxClock] >> 4) / 16; }
    uint64_t byteNs() { return 10000000000ull / baud(); }
    void lock() { CHECK(!locked); locked = true; }
    void unlock() { CHECK(locked); locked = false; }
    void delay(unsigned us) { step(us * 1000ull); }
    bool rfr() const { return !(regs.at(R::ManualRfr) >> 31) && rxFifo.size() < regs.at(R::RxRfrMark); }
    void level() {
        if (regs[R::TxWatermark] && txFifo.size() < regs[R::TxWatermark]) txIrq |= R::TxMark;
        if (regs[R::RxWatermark] && rxFifo.size() >= regs[R::RxWatermark]) rxIrq |= R::RxMark;
    }
    uint32_t read(uint32_t reg) {
        level();
        switch (reg) {
        case R::Status: return (txActive ? uint32_t(R::TxActive) : 0) | (rxActive ? uint32_t(R::RxActive) : 0);
        case R::TxIrq: return txIrq;
        case R::RxIrq: return rxIrq;
        case R::TxFifoStatus: return uint32_t(txFifo.size());
        case R::RxFifoStatus: return uint32_t(rxFifo.size());
        case R::RxFifo: {
            CHECK(!rxFifo.empty());
            const uint8_t byte = rxFifo.front();
            rxFifo.pop_front();
            return byte;
        }
        default: return regs[reg];
        }
    }
    void write(uint32_t reg, uint32_t value) {
        switch (reg) {
        case R::TxIrqClear: txIrq &= ~value; return;
        case R::RxIrqClear: rxIrq &= ~value; return;
        case R::TxFifo:
            CHECK(txActive && txFifo.size() < 16);
            txFifo.push_back(value);
            return;
        case R::TxCommand:
            CHECK(value == R::Start && !txActive && regs[R::TxLength]);
            txActive = true;
            txLeft = regs[R::TxLength];
            inWord = 0;
            nextTx = now + byteNs();
            return;
        case R::RxCommand:
            CHECK(!rxActive);
            rxActive = true;
            return;
        case R::RxControl: if (!stuck || value == R::Abort) rxActive = false; rxIrq |= R::CancelDone; return;
        case R::TxControl: if (!stuck || value == R::Abort) { txActive = false; txFifo.clear(); } return;
        // The settings of a running engine must stay.
        case R::TxClock: case R::RxClock: case R::TxPack0: case R::RxPack0: case R::DmaMode: CHECK(!rxActive && !txActive); break;
        default: break;
        }
        regs[reg] = value;
    }
    bool irq() {
        level();
        const uint32_t on = regs[R::IrqEn];
        return ((on & 4) && (txIrq & regs[R::TxIrqEn])) || ((on & 8) && (rxIrq & regs[R::RxIrqEn]));
    }
    void step(uint64_t ns) {
        const uint64_t end = now + ns;
        while (now < end) {
            now += 100;
            if (txActive && now >= nextTx && !txFifo.empty() && (chipReady || (regs[R::TxConfig] & R::IgnoreCts))) {
                const uint8_t byte = uint8_t(txFifo.front() >> (8 * inWord));
                if (++inWord == 4 || txLeft == 1) { inWord = 0; txFifo.pop_front(); }
                nextTx = now + byteNs();
                // At another speed the chip reads rubbish.
                const bool clear = std::max(baud(), chipBaud) - std::min(baud(), chipBaud) < chipBaud / 50;
                said.push_back(clear ? byte : uint8_t(byte ^ 0xa5));
                if (!--txLeft) { txActive = false; txIrq |= R::Done; }
                if (chip) chip(said.back());
            }
            if (!wire.empty() && now >= nextRx) {
                if (!rfr()) ++held;     // the chip waits
                else {
                    if (rxActive && rxFifo.size() < 16) rxFifo.push_back(wire.front());
                    else ++lost;
                    wire.pop_front();
                    nextRx = now + 10000000000ull / chipBaud;
                    quietAt = now + 16 * 10000000000ull / chipBaud;
                }
            }
            if (quietAt && now >= quietAt) { quietAt = 0; rxIrq |= R::RxLast; }
        }
    }
};
using Uart = a14::BtUart<Engine>;

static std::vector<uint8_t> noise(size_t count, unsigned seed)
{
    std::mt19937 random(seed);
    std::vector<uint8_t> out(count);
    for (uint8_t &b : out) b = uint8_t(random());
    return out;
}
static void collect(Uart &uart, std::vector<uint8_t> &out, uint32_t most = ~0u)
{
    const uint8_t *bytes = nullptr;
    while (const uint32_t count = std::min(uart.peek(&bytes), most)) {
        out.insert(out.end(), bytes, bytes + count);
        uart.taken(count);
        if (most != ~0u) return;
    }
}

static void engine()
{
    Engine hw;
    auto uart = std::make_unique<Uart>(hw);
    // Another job than a UART, no FIFO, no speed
    hw.regs[Uart::FwRevision] = 0x300;
    CHECK(!uart->init());
    hw.regs[Uart::FwRevision] = 0x200;
    hw.regs[Uart::IfDisable] = 1;
    CHECK(!uart->init());
    hw.regs[Uart::IfDisable] = 0;
    CHECK(uart->init() && uart->txDepth == 16 && uart->rxDepth == 16 && !uart->start());
    CHECK(!uart->rate(0, 48000000) && !uart->rate(3200000, 48000000));
    CHECK(uart->rate(115200, 48000000) && hw.regs[Uart::TxClock] == (26u << 4 | 1));
    CHECK(uart->rate(3000000, 48000000) && hw.regs[Uart::RxClock] == (1u << 4 | 1));
    hw.chipBaud = 3000000;
    const uint8_t one[] = {1, 3, 12, 0};
    CHECK(!uart->write(one, 4));     // not started
    CHECK(uart->start() && !uart->start() && !uart->rate(115200, 48000000));

    // Every length, sent and received at the same time, with an interrupt that is up to 100 us late.
    std::mt19937 random(1);
    const std::vector<uint8_t> out = noise(200000, 2), in = noise(200000, 3);
    std::vector<uint8_t> got;
    hw.wire.assign(in.begin(), in.end());
    size_t sent = 0;
    unsigned length = 1;
    while (sent < out.size() || got.size() < in.size()) {
        CHECK(hw.now < 5000000000ull);
        if (sent < out.size() && uart->drained()) {
            const uint32_t n = uart->write(out.data() + sent, uint32_t(std::min<size_t>(length, out.size() - sent)));
            CHECK(n);
            sent += n;
            length = length % 1100 + 1;
            CHECK(!uart->write(one, 4) && !uart->drained());
        }
        hw.step(100 + random() % 100000);
        if (random() % 64 == 0) (void)uart->service();       // the thread looks, too
        for (unsigned i = 0; hw.irq(); ++i) { CHECK(i < 100); bool handled = false; (void)uart->service(&handled); CHECK(handled); }
        if (random() % 4 == 0) collect(*uart, got, random() % 3 ? ~0u : 1 + random() % 700);
    }
    while (!uart->drained()) { hw.step(1000); while (hw.irq()) (void)uart->service(); }
    CHECK(got == in && hw.said == out && !hw.lost && hw.held && uart->sent == out.size() && uart->received == in.size());
    CHECK(!uart->lineErrors && !uart->broken());

    // Nobody takes the bytes: the ring runs full, the chip waits, the interrupt stays quiet, and nothing is lost.
    got.clear();
    hw.wire.assign(in.begin(), in.begin() + 30000);
    for (unsigned i = 0; i < 2500; ++i) { hw.step(20000); for (unsigned k = 0; hw.irq(); ++k) { CHECK(k < 100); (void)uart->service(); } }
    CHECK(uart->pauses == 1 && hw.wire.size() > 21000 && hw.regs[Uart::ManualRfr] >> 31);
    while (got.size() < 30000) {
        CHECK(hw.now < 9000000000ull);
        collect(*uart, got);
        hw.step(20000);
        while (hw.irq()) (void)uart->service();
    }
    CHECK(std::equal(got.begin(), got.end(), in.begin()) && !hw.lost && !(hw.regs[Uart::ManualRfr] >> 31));

    // The chip holds the line: the write waits, and goes on.
    hw.said.clear();
    hw.chipReady = false;
    CHECK(uart->write(out.data(), 1000) == 1000);
    for (unsigned i = 0; i < 100; ++i) { hw.step(100000); for (unsigned k = 0; hw.irq(); ++k) { CHECK(k < 100); (void)uart->service(); } }
    CHECK(hw.said.empty() && !uart->drained());
    hw.chipReady = true;
    while (!uart->drained()) { hw.step(10000); while (hw.irq()) (void)uart->service(); }
    CHECK(hw.said == std::vector<uint8_t>(out.begin(), out.begin() + 1000));

    // A change of speed keeps what has arrived and starts again.
    uart->setFlow(false);
    CHECK((hw.regs[Uart::TxConfig] & 2) && hw.regs[Uart::ManualRfr] >> 31);
    uart->setFlow(true);
    hw.wire.assign({1, 2, 3});
    hw.step(20000);
    CHECK(uart->stop() && !hw.rxActive && !uart->active() && uart->rate(115200, 48000000) && uart->start());
    got.clear();
    collect(*uart, got);
    CHECK((got == std::vector<uint8_t>{1, 2, 3}));
    // An engine that only listens to the harder order, and one that breaks
    hw.stuck = true;
    CHECK(uart->stop() && uart->start());
    hw.stuck = false;
    hw.rxIrq |= 1u << 1;
    CHECK(hw.irq() && uart->service() && uart->broken() && !hw.irq() && !uart->write(one, 4) && !uart->start());
    CHECK(uart->reset() && uart->init() && !uart->broken() && uart->rate(115200, 48000000) && uart->start());
    std::puts("engine: 400,000 bytes both ways at 3 Mbaud, a full ring, a held line, a change of speed, a fault");
}

static void clocks()
{
    struct Gcc {
        std::map<uint32_t, uint32_t> regs{{0x23150, 1u << 31}, {0x23154, 1u << 31}, {0x23158, 1u << 31 | 2}, {0x23168, 1u << 31}, {0x18764, 1u << 31}};
        std::vector<uint32_t> order;
        bool pll = true, root = true;
        uint32_t read(uint32_t reg) { return regs[reg]; }
        void write(uint32_t reg, uint32_t value) {
            order.push_back(reg);
            regs[reg] = value;
            if (reg == 0x52030 && pll) regs[0] |= 1u << 31;
            if (reg == 0x52008) for (auto [r, bit] : {std::pair{0x23150u, 18}, {0x23154u, 19}, {0x23168u, 21}, {0x18764u, 28}})
                if (value >> bit & 1) regs[r] &= ~(1u << 31);
            if (reg == 0x18770 && root) regs[reg] &= ~1u;
        }
        void delay(unsigned) {}
    };
    Gcc gcc;
    gcc.regs[0x52008] = 1u << 22;       // the keyboard's engine
    CHECK(!a14::BtClock<Gcc>{gcc}.on());
    CHECK(gcc.regs[0x52008] == (1u << 28 | 1u << 22 | 0xfu << 18) && gcc.regs[0x18774] == 0x2601);
    // rate = 300 MHz * M / N, with N - M and 2D stored inverted
    CHECK(gcc.regs[0x18778] == 4 && gcc.regs[0x1877c] == 0xffea && gcc.regs[0x18780] == 0xffe6 && 300000000ull * 4 / 25 == a14::BtClock<Gcc>::kHz);
    const size_t writes = gcc.order.size();
    CHECK(!a14::BtClock<Gcc>{gcc}.on() && gcc.order.size() == writes + 3);     // a second time leaves the source alone
    Gcc noPll, noRoot;
    noPll.pll = false;
    noRoot.root = false;
    CHECK(a14::BtClock<Gcc>{noPll}.on() == 1 && a14::BtClock<Gcc>{noRoot}.on() == 3 && !(noRoot.regs[0x52008] >> 28 & 1));
    std::puts("clocks: 48 MHz, and the keyboard's stay on");
}

#ifdef A14_BT_START
// The chip as btqca.c sees it, a WCN6855 with ROM 2.1: it takes the firmware in pieces and answers like Linux's logs of this laptop.
struct Chip {
    Engine &hw;
    uint32_t board, soc;
    std::vector<uint8_t> packet, file;
    std::vector<std::vector<uint8_t>> files;
    uint32_t wantBaud = 0, commands = 0, wakes = 0;
    uint8_t address[6] = {};
    void say(std::vector<uint8_t> bytes) { hw.wire.insert(hw.wire.end(), bytes.begin(), bytes.end()); }
    void complete(uint16_t op, std::vector<uint8_t> tail) {
        std::vector<uint8_t> e{4, 0x0e, uint8_t(3 + tail.size()), 1, uint8_t(op), uint8_t(op >> 8)};
        e.insert(e.end(), tail.begin(), tail.end());
        say(e);
    }
    void byte(uint8_t b) {
        if (packet.empty()) {
            if (b == 0xfd) { ++wakes; say({0xfc}); return; }
            if (b == 0xfc || b == 0xfe) return;
            CHECK(b == 1);      // a wrong speed or a lost byte ends here
        }
        packet.push_back(b);
        if (packet.size() < 4 || packet.size() < 4u + packet[3]) return;
        const std::vector<uint8_t> p = std::move(packet);
        packet.clear();
        command(uint16_t(p[1] | p[2] << 8), std::vector<uint8_t>(p.begin() + 4, p.end()));
    }
    void command(uint16_t op, const std::vector<uint8_t> &p) {
        ++commands;
        if (op == 0xfc48) { CHECK(p.size() == 1 && p[0] == 0x0e); hw.chipBaud = 3000000; return; }     // QCA_BAUDRATE_3000000
        if (op == 0xfc14) { CHECK(p.size() == 8 || p.size() == 6); std::copy_n(p.end() - 6, 6, address); complete(op, {0}); return; }
        if (op == 0x1009) { complete(op, {0, 0, 0, 0, 0, 0x5a, 0xad}); return; }     // the address before it gets one
        if (op != 0xfc00) { complete(op, {0}); return; }
        switch (p.at(0)) {
        case 0x19: {        // product 0x13, patch, ROM 2.1, SoC
            std::vector<uint8_t> v{0, 0x19, 0, 0x13, 0, 0, 0, 0xc0, 0x38, 0x01, 0x02};
            for (unsigned i = 0; i < 4; ++i) v.push_back(uint8_t(soc >> (8 * i)));
            complete(op, v);
            return;
        }
        case 0x23: complete(op, {0, 0x23, 2, uint8_t(board >> 8), uint8_t(board)}); return;
        case 0x20: complete(op, {0, 0x20, 4, 'T', 'E', 'S', 'T'}); return;
        case 0x1e: {
            CHECK(p.size() == 2u + p[1] && hw.baud() == 3000000);
            file.insert(file.end(), p.begin() + 2, p.end());
            const uint32_t whole = 4 + (file[1] | file[2] << 8 | uint32_t(file[3]) << 16);
            // The rampatch says in byte 14 of its body which answers it wants (Linux's qca_tlv_check_data).
            const uint8_t mode = file[0] == 1 ? file[14] : 0;
            CHECK(file.size() <= whole);
            const bool last = file.size() == whole;
            if (last) { files.push_back(file); file.clear(); }
            if (mode == 1 || mode == 3) { if (last) complete(op, {0, 0x1e}); }
            else complete(op, {0, 0x1e});
            return;
        }
        default: complete(op, {0, p[0]}); return;
        }
    }
};

struct Board {
    Engine hw;
    Uart uart{hw};
    Chip chip{hw, 0x0c, 0x400c0210};
    std::string folder;
    std::vector<std::string> asked;
    std::vector<uint8_t> mac;
    struct qbt *core = nullptr;
    std::mt19937 random{7};
    void pass(uint64_t ns) {
        const uint64_t end = hw.now + ns;
        while (hw.now < end) { hw.step(std::min<uint64_t>(end - hw.now, 1000 + random() % 60000)); while (hw.irq()) (void)uart.service(); }
    }
};
static Board *board;

static struct qbt_platform platform()
{
    struct qbt_platform p = {};
    p.allocate = [](void *, size_t n) { return std::malloc(n); };
    p.release = [](void *, void *m, size_t) { std::free(m); };
    p.now_ns = [](void *) { return board->hw.now; };
    p.uart_write = [](void *, const uint8_t *b, size_t n) { return size_t(board->uart.write(b, uint32_t(n))); };
    p.uart_drained = [](void *) { return board->uart.drained(); };
    p.uart_speed = [](void *, uint32_t baud) { return board->uart.stop() && board->uart.rate(baud, 48000000) && board->uart.start() ? 0 : -5; };
    p.uart_flow = [](void *, bool on) { board->uart.setFlow(on); return 0; };
    p.clock = [](void *, bool on) { return on ? 0 : -16; };
    p.pump = [](void *) {
        const uint8_t *bytes = nullptr;
        while (const uint32_t count = board->uart.peek(&bytes)) {
            const size_t used = qbt_receive(board->core, bytes, count);
            if (!used) break;
            board->uart.taken(uint32_t(used));
        }
    };
    p.wait_until = [](void *, uint64_t until) { board->pass(until > board->hw.now ? std::min<uint64_t>(until - board->hw.now, 1000000) : 1000); };
    p.receive = [](void *, const uint8_t *b, size_t n) { board->mac.insert(board->mac.end(), b, b + n); return n; };
    p.firmware_get = [](void *, const char *name, const uint8_t **data, size_t *size) {
        board->asked.push_back(name);
        std::ifstream f(board->folder + "/" + (name + 4), std::ios::binary);
        if (!f) return -2;
        const std::string all((std::istreambuf_iterator<char>(f)), {});
        uint8_t *copy = static_cast<uint8_t *>(std::malloc(all.size()));
        std::copy(all.begin(), all.end(), copy);
        *data = copy;
        *size = all.size();
        return 0;
    };
    p.firmware_put = [](void *, const uint8_t *data, size_t) { std::free(const_cast<uint8_t *>(data)); };
    p.log = [](void *, int, const char *line) { std::printf("  %s\n", line); };
    return p;
}

static void start(const char *folder, uint32_t boardId, uint32_t soc)
{
    const auto owner = std::make_unique<Board>();
    board = owner.get();
    board->folder = folder;
    board->chip.board = boardId;
    board->chip.soc = soc;
    board->hw.chip = [](uint8_t b) { board->chip.byte(b); };
    const struct qbt_platform p = platform();
    board->core = qbt_create(&p);
    CHECK(board->core && board->uart.init() && board->uart.rate(115200, 48000000) && board->uart.start());
    const uint8_t address[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    const int error = qbt_boot(board->core, 3000000, address);
    std::printf("start %d after %.2f s, %u commands, files:", error, double(board->hw.now) / 1e9, board->chip.commands);
    for (const std::string &name : board->asked) std::printf(" %s", name.c_str());
    std::puts("");
    CHECK(!error && board->chip.files.size() == 2 && !board->hw.lost);
    for (unsigned i = 0; i < 6; ++i) CHECK(board->chip.address[i] == address[i]);
    // The patch arrives as it is in the file; the settings get the speed and the sleep protocol written into them.
    std::ifstream f(std::string(folder) + "/wcnhpbtfw21.tlv", std::ios::binary);
    const std::string patch((std::istreambuf_iterator<char>(f)), {});
    CHECK(patch.size() == board->chip.files[0].size() && std::equal(patch.begin(), patch.end(), reinterpret_cast<char *>(board->chip.files[0].data())));
    CHECK(board->chip.files[1][0] == 2);

    // macOS's first command: the chip is woken, answers, and the answer arrives whole.
    qbt_set_service(board->core, true);
    const uint8_t reset[] = {1, 0x03, 0x0c, 0};
    CHECK(!qbt_transmit(board->core, reset, sizeof reset));
    for (unsigned i = 0; i < 200 && board->mac.size() < 7; ++i) { p.pump(nullptr); qbt_step(board->core); board->pass(1000000); }
    CHECK((board->mac == std::vector<uint8_t>{4, 0x0e, 4, 1, 0x03, 0x0c, 0}) && board->chip.wakes);
    CHECK(!qbt_shutdown(board->core));
    qbt_destroy(board->core);
}
#endif

int main(int argc, char **argv)
{
    clocks();
    engine();
#ifdef A14_BT_START
    CHECK(argc == 2);
    start(argv[1], 0x010c, 0x400c0210);     // the board's own settings
    start(argv[1], 0x0777, 0x400c1211);     // an unknown board, and the chip of the other factory
#else
    (void)argc;
    (void)argv;
#endif
    std::puts("a14-bluetooth PASS");
}
