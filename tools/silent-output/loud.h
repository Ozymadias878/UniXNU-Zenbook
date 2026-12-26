// SPDX-License-Identifier: MIT
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include "samples.h"

// Makes the small speakers louder without going past full scale, which the kernel keeps 3 dB below what the amplifiers take, as Linux does.
// The upper part of the volume amplifies up to kBoostDb, and wherever a peak would not fit, a limiter turns it down, starting before the
// peak comes. With more power on average, the lowest notes go first: these speakers hardly play them, but their cones would move most.
// Headphones get the samples as they are, but as late, so that both have the same delay.
#define kBoostDb 9.0f
#define kAhead 128                     // frames that the limiter looks ahead, 2.7 ms
typedef struct {
    float late[kAhead][2], need[kAhead], even[kAhead];  // of the last frames: the sound, the gain that fits, and that one evened out
    unsigned at;
    float held, boost;
    double sum;
    float low[2][2];                   // the high-pass filter's memory
} Loud;

static inline void loudClear(Loud *l)
{
    memset(l, 0, sizeof *l);
    for (unsigned i = 0; i < kAhead; ++i) l->need[i] = l->even[i] = 1;
    l->held = l->boost = 1;
    l->sum = kAhead;
}
// db: how loud, up to kBoostDb. The part of it below 0 is not done here but in hardware.
static inline void loud(Loud *l, float *to, const float *from, unsigned frames, float db, bool ear)
{
    // Second order, 100 Hz at 48 kHz (Butterworth).
    static const float b = 0.990786f, a1 = -1.981488f, a2 = 0.981658f;
    const float wish = !ear && db > 0 ? powf(10, fminf(db, kBoostDb) / 20) : 1;
    for (unsigned i = 0; i < frames; ++i) {
        float in[2];
        l->boost += (wish - l->boost) * 0.002f;  // 10 ms, against clicks
        for (unsigned c = 0; c < 2; ++c) {
            const float x = clamp(from[2 * i + c], -4, 4), y = b * x + l->low[c][0];
            l->low[c][0] = -2 * b * x - a1 * y + l->low[c][1];
            l->low[c][1] = b * x - a2 * y;
            for (unsigned k = 0; k < 2; ++k) if (fabsf(l->low[c][k]) < 1e-12f) l->low[c][k] = 0;
            in[c] = (ear ? x : y) * l->boost;
        }
        const float peak = fmaxf(fabsf(in[0]), fabsf(in[1]));
        const unsigned at = l->at;
        l->need[at] = peak > 1 ? 1 / peak : 1;
        // Never more than any of the last kAhead frames allows, and back up in about 0.15 s.
        float least = 1;
        for (unsigned k = 0; k < kAhead; ++k) least = l->need[k] < least ? l->need[k] : least;
        l->held = fminf(least, l->held + (1 - l->held) * 0.00014f);
        l->sum += (double)l->held - l->even[at];
        l->even[at] = l->held;
        l->late[at][0] = in[0];
        l->late[at][1] = in[1];
        l->at = (at + 1) % kAhead;     // the oldest, whose every neighbour since is counted in the sum
        const float gain = (float)(l->sum / kAhead);
        for (unsigned c = 0; c < 2; ++c) to[2 * i + c] = clamp(l->late[l->at][c] * gain, -1, 1);
    }
}
