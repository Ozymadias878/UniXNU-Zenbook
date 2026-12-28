// SPDX-License-Identifier: GPL-2.0-only
// How bright the camera's pictures are: from the mean level of a picture to the sensor's exposure time and gain. The level is linear in
// time x gain until points clip, so one step goes most of the way; steps are limited to a factor of four, and a band of a fifth around the
// aim counts as good. The time grows first, to its longest, and only then the gain, which adds noise.
// The caller lets a few pictures pass between steps: a new setting shows two pictures later.
#pragma once
#include <stdint.h>

namespace a14 {

struct CamExposure {
    static constexpr uint32_t kAim = 240;       // the meter's level above black, of 959 (200 left rooms grey, a14-usb-68)
    uint32_t leastLines, mostLines, leastGain, mostGain;
    uint32_t lines, gain;
    bool settled = false;       // within the band, or at an end of the range
    unsigned steps = 0;

    // green: the picture's mean green level above black, 0 to 959. Answers whether lines or gain changed.
    bool step(uint32_t green) {
        if (green * 10 >= kAim * 8 && green * 10 <= kAim * 12) { settled = true; return false; }
        const uint64_t now = uint64_t(lines) * gain, least = uint64_t(leastLines) * leastGain, most = uint64_t(mostLines) * mostGain;
        uint64_t want = now * kAim / (green ? green : 1);
        if (want > now * 4) want = now * 4;
        if (want < now / 4) want = now / 4;
        if (want > most) want = most;
        if (want < least) want = least;
        uint32_t newLines = uint32_t(want / leastGain);
        if (newLines > mostLines) newLines = mostLines;
        if (newLines < leastLines) newLines = leastLines;
        uint32_t newGain = newLines < mostLines ? leastGain : uint32_t(want / newLines);
        if (newGain > mostGain) newGain = mostGain;
        if (newGain < leastGain) newGain = leastGain;
        if (newLines == lines && newGain == gain) { settled = true; return false; }
        lines = newLines;
        gain = newGain;
        settled = false;
        ++steps;
        return true;
    }
};

}  // namespace a14
