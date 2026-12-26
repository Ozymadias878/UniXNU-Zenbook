// SPDX-License-Identifier: MIT
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// The volume. Half way is a quarter of the way down in dB, which sounds about half as loud.
#define kLeastDb (-49.0f)
static inline float clamp(float v, float least, float most) { return !(v > least) ? least : v > most ? most : v; }
static inline float toDb(float scalar) { const float down = 1 - clamp(scalar, 0, 1); return kLeastDb * down * down; }
static inline float toScalar(float db) { return 1 - sqrtf(clamp(db, kLeastDb, 0) / kLeastDb); }

// The way to the amplifiers takes 16 bits, and the one from the microphones gives them.
static inline void toWire(int16_t *to, const float *from, uint32_t samples, bool silent)
{
    for (uint32_t i = 0; i < samples; ++i) to[i] = silent ? 0 : (int16_t)lrintf(clamp(from[i], -1, 1) * 32767);
}
static inline void fromWire(float *to, const int16_t *from, uint32_t samples, bool silent)
{
    for (uint32_t i = 0; i < samples; ++i) to[i] = silent ? 0 : from[i] / 32768.0f;
}
