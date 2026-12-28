// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The way that samples take through the audio processor (AudioReach), and the messages that build it: from a buffer in memory over the
// decoder and the converter of its sound framework to the DMA channel that feeds the speakers' or headphones' part of the codec. The built-in microphones'
// samples go the other way: from their part's DMA channel over a converter and an encoder to memory. All is 48 kHz, 16 bits, stereo.
// The messages are as UniXNU-sheng ShengAudioReach.c and Linux's audioreach.c make them; the numbers of the two halves are those of this
// laptop's topology file. All are made by the compiler, so that they take no room in the kernel's code.
// The packets' head (GPR) is described in A14SoundLink.h.
namespace a14 {

struct SoundPacket {
    uint32_t w[104] = {};
    uint32_t n = 0;

    constexpr void put(uint32_t v) { w[n++] = v; }
    template<class... T> constexpr void add(T... v) { (put(uint32_t(v)), ...); }
    constexpr void begin(uint32_t to, uint32_t what) { add(0, 2 | 3 << 8, 0x2001, to, 0, what, 0, 0, 0, 0); }
    // A parameter of a module: whose, which, how many bytes, no error. Its bytes are padded to 8.
    constexpr uint32_t of(uint32_t module, uint32_t which) { add(module, which, 0, 0); return n; }
    constexpr void end(uint32_t from) {
        if ((n - from) & 1) put(0);
        w[from - 2] = 4 * (n - from);
    }
    constexpr void done(bool payload = true) {
        if (payload) w[9] = 4 * (n - 10);
        w[0] = (4 * n) << 8 | 0x60;
    }
};

// One such way. The halves are the audio processor's subgraphs.
struct SoundPlan {
    uint32_t stream, device, buffers;    // its halves, and the module that hands over the memory
    uint32_t handOver, handedOver;       // the message for a piece of memory, and its answer
    uint32_t numbers;                    // of its other messages, so that their answers can be told apart
    uint32_t setUps;
    SoundPacket setUp[5];
};
namespace sound { extern const SoundPlan kPlay, kPlayEar, kPlayHdmi, kRecord, kRecordEar; }

class SoundGraph {
public:
    static constexpr uint32_t kManager = 1, kStream = 0x4001, kDevice = 0x4005, kRecordStream = 0x4004, kRecordDevice = 0x4018;
    static constexpr uint32_t kBuffers = 0x6001, kDecoder = 0x6002, kConverter = 0x6003, kSpeakers = 0x6052;
    static constexpr uint32_t kEarStream = 0x4002, kEarDevice = 0x4007, kEarBuffers = 0x6010, kEarDecoder = 0x6011, kEarConverter = 0x6012,
                              kEar = 0x6072;
    static constexpr uint32_t kHeadsetStream = 0x4003, kHeadsetDevice = 0x4019, kHeadsetConverter = 0x6022, kHeadsetEncoder = 0x6023,
                              kHeadsetBuffers = 0x6024, kHeadset = 0x6192;
    static constexpr uint32_t kHdmiStream = 0x4006, kHdmiDevice = 0x4008, kHdmiBuffers = 0x6040, kHdmiDecoder = 0x6041, kHdmiConverter = 0x6042,
                              kHdmi = 0x60a2;
    static constexpr uint32_t kRecordConverter = 0x6032, kEncoder = 0x6033, kRecordBuffers = 0x6034, kMicrophones = 0x6182;
    static constexpr uint32_t kOpen = 0x01001000, kPrepare = 0x01001001, kStart = 0x01001002, kStop = 0x01001003, kSet = 0x01001006;
    static constexpr uint32_t kMap = 0x0100100c, kMapped = 0x02001001, kResult = 0x02001005, kWrite = 0x0400100a, kWritten = 0x05001004;
    static constexpr uint32_t kRead = 0x0400100b, kHasRead = 0x05001005;
    static constexpr uint32_t kPieces = 4, kPieceFrames = 480, kPieceBytes = 4 * kPieceFrames;  // 10 ms each
    static constexpr uint32_t kRoom = 0x2000;  // what is mapped, in pages of 4 KB
    static constexpr uint32_t kMost = 104, kPatienceMs = 2000;
    static_assert(kPieces * kPieceBytes <= kRoom);

    // Up to kUp everything is set up once; from there on it runs, and stops, as often as needed.
    enum Step : uint32_t { kOpenDevice, kSetDevice, kOpenStream, kSetStream, kSetBuffers, kMapMemory, kUp, kPrepareDevice = kUp, kPrepareStream,
                           kStartDevice, kStartStream, kRunning, kStopStream, kStopDevice };
    uint32_t step = kOpenDevice, failed = 0;  // failed: the status, ~0 without an answer, ~1 without a map, ~2 for a piece that says nonsense
    uint32_t queued = 0, played = 0;          // pieces; played: or recorded
    uint32_t filled = 0;                      // bytes of the piece that was recorded last

    explicit SoundGraph(uint64_t address, const SoundPlan &p = sound::kPlay)
        : plan(p), memory(address | uint64_t(1) << 32), number(p.numbers) {}  // the first of the processor's address spaces

    bool broken() const { return failed; }
    void stop() { if (step == kRunning) step = kStopStream; }
    bool wantsPiece() const { return step == kRunning && !failed && queued - played < kPieces; }

    // The next message in out[kMost], as a number of words, or 0 while there is nothing to say.
    uint32_t next(uint32_t now, uint32_t *out);
    // The message that hands over the piece number queued % kPieces: full to be played, or empty to be filled.
    uint32_t piece(uint32_t *out);
    // Takes one packet. True when it was meant for this.
    bool answer(const uint32_t *in, uint32_t words);

private:
    const SoundPlan &plan;
    uint64_t memory;
    uint32_t handle = 0, number, since = 0;
    bool waiting = false;

    static uint32_t copy(const SoundPacket &p, uint32_t *out) {
        for (uint32_t i = 0; i < p.n; ++i) out[i] = p.w[i];
        return p.n;
    }
};

namespace sound {
struct Module { uint32_t what, number, inputs, outputs; };
struct Link { uint32_t from, to; };

// One half: a subgraph with one container, both under one number. direction: 1 to a device or from it, 2 from memory. use: 1 playback,
// 2 recording. place: 1 a stream's, 4 a device's.
template<uint32_t M, uint32_t L>
constexpr SoundPacket open(uint32_t half, uint32_t direction, uint32_t use, uint32_t place, const Module (&modules)[M], const Link (&links)[L],
                           uint32_t used)
{
    SoundPacket p;
    p.begin(SoundGraph::kManager, SoundGraph::kOpen);
    uint32_t from = p.of(1, 0x08001001);  // the subgraph: low latency, direction, use
    p.add(1, half, 3, 0x0800100e, 4, 2, 0x0800100f, 4, direction, 0x08001010, 4, use);
    p.end(from);
    from = p.of(1, 0x08001000);           // the container: a general one, its place, 8 KB of stack, in the audio processor
    p.add(1, half, 4, 0x08001011, 8, 1, 0x0b001001, 0x08001012, 4, place, 0x08001013, 4, 8192, 0x08001014, 4, 2);
    p.end(from);
    from = p.of(1, 0x08001002);
    p.add(1, half, half, M);
    for (const Module &m : modules) p.add(m.what, m.number);
    p.end(from);
    from = p.of(1, 0x08001003);
    p.put(M);
    for (const Module &m : modules) p.add(m.number, 1, 0x08001015, 8, m.inputs, m.outputs);
    p.end(from);
    from = p.of(1, 0x08001004);
    p.put(used);
    for (uint32_t i = 0; i < used; ++i) p.add(links[i].from, 1, links[i].to, 2);
    p.end(from);
    p.done();
    return p;
}

constexpr void output(SoundPacket &p, uint32_t module, uint32_t order)  // order: 1 left and right by turns, 3 one after the other
{
    const uint32_t from = p.of(module, 0x08001008);
    p.add(1, 0x09001000, 20, 16 | 1 << 16, 16 | 15 << 16, 1 | order << 16, 2 << 16, 1 | 2 << 8);
    p.end(from);
}

// part, way: the DMA of which part of the codec, and which of its ways.
constexpr SoundPacket setDevice(uint32_t module, uint32_t part, uint32_t way)
{
    using G = SoundGraph;
    SoundPacket p;
    p.begin(G::kManager, G::kSet);
    uint32_t from = p.of(module, 0x08001017);
    p.add(48000, 16 | 2 << 16, 1);
    p.end(from);
    from = p.of(module, 0x08001018);  // the shortest pieces
    p.add(1);
    p.end(from);
    from = p.of(module, 0x08001063);  // two channels
    p.add(part, way, 3);
    p.end(from);
    from = p.of(module, 0x08001176);
    p.add(0);
    p.end(from);
    p.done();
    return p;
}

// controller: which DisplayPort controller sends the sound (Linux's audioreach_display_port_set_media_format). Left and right are layout 0.
constexpr SoundPacket setScreen(uint32_t module, uint32_t controller)
{
    using G = SoundGraph;
    SoundPacket p;
    p.begin(G::kManager, G::kSet);
    uint32_t from = p.of(module, 0x08001017);
    p.add(48000, 16 | 2 << 16, 1);
    p.end(from);
    from = p.of(module, 0x08001018);
    p.add(1);
    p.end(from);
    from = p.of(module, 0x08001154);
    p.add(0, 0, controller);
    p.end(from);
    p.done();
    return p;
}

constexpr SoundPacket setStream(uint32_t first, uint32_t second, uint32_t secondOrder)
{
    SoundPacket p;
    p.begin(SoundGraph::kManager, SoundGraph::kSet);
    output(p, first, 1);
    output(p, second, secondOrder);
    p.done();
    return p;
}

constexpr SoundPacket setBuffers(uint32_t module)
{
    SoundPacket p;
    p.begin(module, SoundGraph::kSet);
    const uint32_t from = p.of(module, 0x0800100c);
    p.add(1, 0x09001000, 36, 48000, 16 | 1 << 16, 16 | 15 << 16, 1 | 2 << 16, 1 | 2 << 8);
    p.end(from);
    p.done();
    return p;
}

inline constexpr Module kFromMemory[] = {{0x07001000, SoundGraph::kBuffers, 0, 1}, {0x07001005, SoundGraph::kDecoder, 1, 1},
                                         {0x07001003, SoundGraph::kConverter, 1, 1}};
inline constexpr Module kToSpeakers[] = {{0x07001023, SoundGraph::kSpeakers, 1, 0}};
inline constexpr Link kLinks[] = {{SoundGraph::kBuffers, SoundGraph::kDecoder}, {SoundGraph::kDecoder, SoundGraph::kConverter},
                                  {SoundGraph::kConverter, SoundGraph::kSpeakers}};
inline constexpr Module kFromMicrophones[] = {{0x07001024, SoundGraph::kMicrophones, 0, 1}};
inline constexpr Module kToMemory[] = {{0x07001003, SoundGraph::kRecordConverter, 1, 1}, {0x07001004, SoundGraph::kEncoder, 1, 1},
                                       {0x07001001, SoundGraph::kRecordBuffers, 1, 0}};
inline constexpr Link kRecordLinks[] = {{SoundGraph::kMicrophones, SoundGraph::kRecordConverter}, {SoundGraph::kRecordConverter, SoundGraph::kEncoder},
                                        {SoundGraph::kEncoder, SoundGraph::kRecordBuffers}};
inline constexpr Module kFromMemoryToo[] = {{0x07001000, SoundGraph::kEarBuffers, 0, 1}, {0x07001005, SoundGraph::kEarDecoder, 1, 1},
                                            {0x07001003, SoundGraph::kEarConverter, 1, 1}};
inline constexpr Module kToEar[] = {{0x07001023, SoundGraph::kEar, 1, 0}};
inline constexpr Link kEarLinks[] = {{SoundGraph::kEarBuffers, SoundGraph::kEarDecoder}, {SoundGraph::kEarDecoder, SoundGraph::kEarConverter},
                                     {SoundGraph::kEarConverter, SoundGraph::kEar}};
// The headphones' part is 1, the speakers' 2, the microphones' (voice) 3; all use their first way.
inline constexpr SoundPlan kPlay = {
    SoundGraph::kStream, SoundGraph::kDevice, SoundGraph::kBuffers, SoundGraph::kWrite, SoundGraph::kWritten, 0x1000, 5,
    {open(SoundGraph::kDevice, 1, 1, 1, kToSpeakers, kLinks, 0), setDevice(SoundGraph::kSpeakers, 2, 1),
     open(SoundGraph::kStream, 2, 1, 1, kFromMemory, kLinks, 3), setStream(SoundGraph::kDecoder, SoundGraph::kConverter, 3), setBuffers(SoundGraph::kBuffers)}};
inline constexpr SoundPlan kPlayEar = {
    SoundGraph::kEarStream, SoundGraph::kEarDevice, SoundGraph::kEarBuffers, SoundGraph::kWrite, SoundGraph::kWritten, 0x10000000, 5,
    {open(SoundGraph::kEarDevice, 1, 1, 1, kToEar, kEarLinks, 0), setDevice(SoundGraph::kEar, 1, 1),
     open(SoundGraph::kEarStream, 2, 1, 1, kFromMemoryToo, kEarLinks, 3), setStream(SoundGraph::kEarDecoder, SoundGraph::kEarConverter, 3),
     setBuffers(SoundGraph::kEarBuffers)}};
inline constexpr Module kFromMemoryHdmi[] = {{0x07001000, SoundGraph::kHdmiBuffers, 0, 1}, {0x07001005, SoundGraph::kHdmiDecoder, 1, 1},
                                             {0x07001003, SoundGraph::kHdmiConverter, 1, 1}};
inline constexpr Module kToHdmi[] = {{0x07001069, SoundGraph::kHdmi, 1, 0}};
inline constexpr Link kHdmiLinks[] = {{SoundGraph::kHdmiBuffers, SoundGraph::kHdmiDecoder}, {SoundGraph::kHdmiDecoder, SoundGraph::kHdmiConverter},
                                      {SoundGraph::kHdmiConverter, SoundGraph::kHdmi}};
// The HDMI socket hangs on DisplayPort controller 2.
inline constexpr SoundPlan kPlayHdmi = {
    SoundGraph::kHdmiStream, SoundGraph::kHdmiDevice, SoundGraph::kHdmiBuffers, SoundGraph::kWrite, SoundGraph::kWritten, 0x40000000, 5,
    {open(SoundGraph::kHdmiDevice, 1, 1, 1, kToHdmi, kHdmiLinks, 0), setScreen(SoundGraph::kHdmi, 2),
     open(SoundGraph::kHdmiStream, 2, 1, 1, kFromMemoryHdmi, kHdmiLinks, 3), setStream(SoundGraph::kHdmiDecoder, SoundGraph::kHdmiConverter, 3),
     setBuffers(SoundGraph::kHdmiBuffers)}};
inline constexpr SoundPlan kRecord = {
    SoundGraph::kRecordStream, SoundGraph::kRecordDevice, SoundGraph::kRecordBuffers, SoundGraph::kRead, SoundGraph::kHasRead, 0x1000000, 4,
    {open(SoundGraph::kRecordDevice, 1, 2, 4, kFromMicrophones, kRecordLinks, 0), setDevice(SoundGraph::kMicrophones, 3, 1),
     open(SoundGraph::kRecordStream, 1, 2, 4, kToMemory, kRecordLinks, 3), setStream(SoundGraph::kRecordConverter, SoundGraph::kEncoder, 1), {}}};
inline constexpr Module kFromHeadset[] = {{0x07001024, SoundGraph::kHeadset, 0, 1}};
inline constexpr Module kToMemoryToo[] = {{0x07001003, SoundGraph::kHeadsetConverter, 1, 1}, {0x07001004, SoundGraph::kHeadsetEncoder, 1, 1},
                                          {0x07001001, SoundGraph::kHeadsetBuffers, 1, 0}};
inline constexpr Link kHeadsetLinks[] = {{SoundGraph::kHeadset, SoundGraph::kHeadsetConverter}, {SoundGraph::kHeadsetConverter, SoundGraph::kHeadsetEncoder},
                                         {SoundGraph::kHeadsetEncoder, SoundGraph::kHeadsetBuffers}};
// A headset's microphone comes over the headphones' part, on its fourth way.
inline constexpr SoundPlan kRecordEar = {
    SoundGraph::kHeadsetStream, SoundGraph::kHeadsetDevice, SoundGraph::kHeadsetBuffers, SoundGraph::kRead, SoundGraph::kHasRead, 0x20000000, 4,
    {open(SoundGraph::kHeadsetDevice, 1, 2, 4, kFromHeadset, kHeadsetLinks, 0), setDevice(SoundGraph::kHeadset, 1, 4),
     open(SoundGraph::kHeadsetStream, 1, 2, 4, kToMemoryToo, kHeadsetLinks, 3), setStream(SoundGraph::kHeadsetConverter, SoundGraph::kHeadsetEncoder, 1), {}}};
}  // namespace sound

inline uint32_t SoundGraph::next(uint32_t now, uint32_t *out)
{
    if (failed) return 0;
    if (waiting) {
        if (now - since >= kPatienceMs) failed = ~0u;
        return 0;
    }
    if (step == kRunning) return 0;
    if (step == plan.setUps) step = kMapMemory;
    uint32_t words;
    if (step < kMapMemory) words = copy(plan.setUp[step], out);
    else {
        SoundPacket p;
        if (step == kMapMemory) {
            p.begin(kManager, kMap);
            p.n = 6;
            p.add(3 | 1 << 16, 0, memory, memory >> 32, kRoom, 0, 0, 0, 0);
            p.done(false);
        } else {
            const bool device = step == kPrepareDevice || step == kStartDevice || step == kStopDevice;
            p.begin(kManager, step < kStartDevice ? kPrepare : step < kRunning ? kStart : kStop);
            const uint32_t from = p.of(1, 0x08001005);
            p.add(1, device ? plan.device : plan.stream);
            p.end(from);
            p.done();
        }
        words = copy(p, out);
    }
    out[4] = ++number;
    waiting = true;
    since = now;
    return words;
}

inline uint32_t SoundGraph::piece(uint32_t *out)
{
    const uint64_t at = memory + queued % kPieces * kPieceBytes;
    SoundPacket p;
    p.begin(plan.buffers, plan.handOver);
    p.n = 6;
    p.add(at, at >> 32, handle, kPieceBytes, 0, 0, 0, 0);
    if (plan.handOver == kWrite) p.add(0, 0, 0);
    p.done(false);
    p.w[4] = plan.numbers + queued++;  // so that a late answer to one graph is none to another
    return copy(p, out);
}

inline bool SoundGraph::answer(const uint32_t *in, uint32_t words)
{
    if (words < 7 || (in[0] & 0xff) != 0x60 || in[0] >> 8 < 28 || in[0] >> 8 > 4 * words || (in[1] & 0xffff) != (3 | 2 << 8) ||
        in[3] != 0x2001) return false;
    const uint32_t bytes = (in[0] >> 8) - 24;
    if (in[5] == plan.handedOver) {  // address, handle, status; or status, address, handle, bytes, and when that was
        if (in[4] != plan.numbers + played || played == queued) return false;
        ++played;
        uint32_t status = bytes >= 16 ? in[9] : 0;
        if (plan.handOver == kRead) {
            // Linux's header has an offset after the bytes, but the time comes there: the samples always start at the piece's start.
            filled = bytes >= 20 ? in[10] : 0;
            status = in[6] ? in[6] : filled % 4 || filled > kPieceBytes ? ~2u : 0;
            if (status) filled = 0;
        }
        if (!failed && step == kRunning) failed = status;
        return true;
    }
    if (!waiting || in[4] != number) return false;
    if (in[5] == kMapped && step == kMapMemory) {
        handle = in[6];
        if (!handle) failed = ~1u;
    }
    else if (in[5] != kResult || bytes < 8) return false;
    else if (in[7]) failed = in[7];
    waiting = false;
    if (step == kStopDevice) played = queued;  // whatever was left is not coming back
    if (!failed) step = step == kStopDevice ? uint32_t(kUp) : step + 1;
    return true;
}

}  // namespace a14
