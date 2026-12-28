// SPDX-License-Identifier: GPL-2.0-only
// A few raw pictures from the sensor into one buffer, in the order of Linux's camss: decoder reset, writer, decoder, lanes, sensor; and
// off again in the same order. The caller has the picture path's clocks on, the sensor powered (so the light is on) and a buffer that the
// writer can reach. Every picture goes to the start of the same buffer.
//
// The writer puts data wherever its address register points, and nothing between it and the memory checks that here. So this gives it
// the address again after every picture, as Linux does, watches which address it took, and stops at once when that is not the buffer's.
// The caller keeps room behind the picture that stays untouched if all is well, and takes the clocks away before it gives the buffer back.
//
// Never log picture data. What comes out of here are counts and register values.
#pragma once
#include <stdint.h>

namespace a14 {

struct CamShot {
    int sensorError = 0;            // A14CamSensor.h start()
    bool decoderReset = false, sensorStopped = false;
    bool strayed = false;           // the writer took an address outside the buffer
    unsigned pictures = 0, updates = 0, ms = 0, settings = 0;
    uint32_t packets = 0, crcErrors = 0, top = 0, rx = 0, rdi = 0;
    uint32_t firstAddress = 0, lastAddress = 0;     // what the writer said it took: the first that was not 0, and the last
    uint32_t faults[3] = {};        // the writer's violation and overflow registers
};

// stride * height bytes at `base` are the picture; `room` bytes from `base` on belong to the caller.
template <class Sensor, class Phy, class Csid, class Writer, class Time>
CamShot camCapture(Sensor &sensor, Phy &phy, Csid &csid, Writer &writer, Time &time, uint32_t base, uint32_t room, uint32_t stride, uint32_t height,
                   uint32_t timerHz, unsigned wanted, unsigned mostMs)
{
    CamShot shot;
    if (!base || room < stride * height || base + room < base) return shot;
    shot.decoderReset = csid.reset();
    writer.start(stride, height);
    writer.target(base);
    csid.update();
    csid.stream(true, Sensor::kLanes, 0x10, 4, Sensor::kDataType);      // data lanes 0 and 1 of receiver 4
    phy.lanesOn(Sensor::kLanes, Phy::settle(Sensor::kLinkHz, timerHz));
    shot.sensorError = sensor.start();
    shot.settings = sensor.sent;
    for (; !shot.sensorError && shot.ms < mostMs; ++shot.ms) {
        time.sleep(1);
        const bool finished = csid.poll();
        const uint32_t taken = writer.last();
        if (taken && taken != ~0u) {
            if (!shot.firstAddress) shot.firstAddress = taken;
            shot.lastAddress = taken;
            if (taken < base || taken - base >= room) { shot.strayed = true; break; }
        }
        if (!finished) continue;
        if (csid.pictures >= wanted) break;
        writer.target(base);
        csid.update();
    }
    writer.stop();
    csid.stream(false, Sensor::kLanes, 0x10, 4, Sensor::kDataType);
    phy.lanesOff();
    shot.sensorStopped = sensor.stop();
    time.sleep(40);     // more than one picture's time
    (void)csid.poll();
    shot.pictures = csid.pictures;
    shot.updates = csid.updates;
    shot.packets = csid.packets();
    shot.crcErrors = csid.crcErrors();
    shot.top = csid.topSeen;
    shot.rx = csid.rxSeen;
    shot.rdi = csid.rdiSeen;
    shot.faults[0] = writer.io.read(Writer::Violation);
    shot.faults[1] = writer.io.read(Writer::Overflow);
    shot.faults[2] = writer.io.read(Writer::ImageViolation);
    return shot;
}

// Pictures one after the other for a while, each into the next of a few buffers in turn, so that a finished picture stays whole while the
// next ones are written. each(index, number) gets the buffer of every finished picture and answers whether to go on; it has to come back
// well within a picture's time, because the writer needs its next address before the next picture starts (about 17 ms after one ends).
// A picture is counted as late and not handed out when the writer had no new address for it, or when its end and a picture's start are
// found in the same look at the decoder: then too much time has passed to know that the buffer is not being written again.
struct CamRun {
    int sensorError = 0;
    bool decoderReset = false, sensorStopped = false, strayed = false;
    unsigned pictures = 0, late = 0, ms = 0;
    uint32_t packets = 0, crcErrors = 0, rdi = 0;
};

template <class Sensor, class Phy, class Csid, class Writer, class Time, class Each>
CamRun camStream(Sensor &sensor, Phy &phy, Csid &csid, Writer &writer, Time &time, const uint32_t *buffers, unsigned count, uint32_t stride,
                 uint32_t height, uint32_t timerHz, unsigned mostMs, Each &&each, const uint32_t *stop = nullptr)
{
    CamRun run;
    if (!count) return run;
    for (unsigned i = 0; i < count; ++i) if (!buffers[i] || buffers[i] + stride * height < buffers[i]) return run;
    const auto ours = [&](uint32_t address) {
        for (unsigned i = 0; i < count; ++i) if (buffers[i] == address) return true;
        return false;
    };
    run.decoderReset = csid.reset();
    writer.start(stride, height);
    writer.target(buffers[0]);
    csid.update();
    csid.stream(true, Sensor::kLanes, 0x10, 4, Sensor::kDataType);
    phy.lanesOn(Sensor::kLanes, Phy::settle(Sensor::kLinkHz, timerHz));
    run.sensorError = sensor.start();
    unsigned given = 1, handed = 0;     // addresses given to the writer; pictures handed out
    for (; !run.sensorError && run.ms < mostMs && !(stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE)); ++run.ms) {
        time.sleep(1);
        const bool finished = csid.poll();
        const uint32_t taken = writer.last();
        if (taken && taken != ~0u && !ours(taken)) { run.strayed = true; break; }
        if (!finished) continue;
        // The writer has taken every address that it was given: this picture is in the last one's buffer, and the next gets its own.
        // Otherwise an address still waits, and this picture went over the one before it.
        // This asks whether the last address was taken, and does not count: one "taken" too many or too few (a broken picture, a14-usb-65)
        // would put two counts apart for good, and no picture would ever be handed out again.
        if (!csid.taken) { ++run.late; continue; }
        const unsigned index = (given - 1) % count;
        writer.target(buffers[given % count]);
        csid.update();
        ++given;
        if (csid.lastRdi & Csid::FrameStart) { ++run.late; continue; }
        if (!each(index, ++handed)) break;
    }
    writer.stop();
    csid.stream(false, Sensor::kLanes, 0x10, 4, Sensor::kDataType);
    phy.lanesOff();
    run.sensorStopped = sensor.stop();
    time.sleep(40);
    (void)csid.poll();
    run.pictures = csid.pictures;
    run.packets = csid.packets();
    run.crcErrors = csid.crcErrors();
    run.rdi = csid.rdiSeen;
    return run;
}

// What a buffer that was filled with `fill` holds now, without saying anything about the picture: how many bytes differ, how many lines
// have such a byte, and how many different byte values there are (one for a buffer that was filled with a single value).
struct CamCount { uint32_t changed = 0, lines = 0, kinds = 0; };

inline CamCount camCount(const volatile uint8_t *bytes, uint32_t stride, uint32_t height, uint8_t fill)
{
    CamCount count;
    uint32_t seen[8] = {};
    for (uint32_t y = 0; y < height; ++y) {
        uint32_t here = 0;
        for (uint32_t x = 0; x < stride; ++x) {
            const uint8_t v = bytes[y * stride + x];
            seen[v >> 5] |= 1u << (v & 31);
            here += v != fill;
        }
        count.changed += here;
        count.lines += here != 0;
    }
    for (uint32_t word : seen) count.kinds += __builtin_popcount(word);
    return count;
}

}  // namespace a14
