// SPDX-License-Identifier: GPL-2.0-only
// From the sensor's raw picture to colour. The sensor has one colour filter over each point, green and blue in even lines, red and green
// in odd ones (with the flip that its tables set, register 0x3820; the other way round a face is blue, a14-usb-65), and sends 10 bits a point, four points in five bytes. This takes the black level off, fills in the two missing colours of
// each point from its neighbours, balances the three colours so that the picture's average is grey, lifts a picture that the sensor
// cannot make brighter, takes out what each filter lets through of the other colours, and bends the levels for a screen. Whole numbers only. The result has 1920x1080 points of four bytes: blue, green, red, 255.
#pragma once
#include <stdint.h>

namespace a14 {

// What a grid of points says about a picture. red, green, blue: means above black, 0 to 959, over the blocks that can tell the light's
// colour: none of them at the top (a lamp or a window is white whatever the light), none nearly black. All 0 when too few are left.
// meter: the mean green level with the middle of the picture counted eight times and bright blocks cut off, for the exposure: the face is
// in the middle, and a lamp is not what the picture is about.
// clipped: how many of every 1000 blocks were at the top.
// floor: the green level that only one block in fifty is below: what the darkest things in the picture read.
struct CamLevels { uint32_t red = 0, green = 0, blue = 0, clipped = 0, meter = 0, floor = 0; };

struct CamColour {
    static constexpr uint32_t kWidth = 1928, kHeight = 1092, kStride = 2416, kOutWidth = 1920, kOutHeight = 1080;
    static constexpr uint32_t kLeft = (kWidth - kOutWidth) / 2, kTop = (kHeight - kOutHeight) / 2;     // both even: the filter's order stays
    static constexpr uint32_t kBlack = 64, kTopLevel = 1023 - kBlack;
    static constexpr uint32_t kRawBytes = kWidth * kHeight * 2, kOutBytes = kOutWidth * kOutHeight * 4;
    uint32_t redGain = 256, greenGain = 256, blueGain = 256;    // in 256ths, 1 to 4 times; the smallest is 1
    uint32_t shade = 0;                                         // stray light, as a green level; taken off after the balance
    uint32_t lift = 256;                                        // in 256ths, 1 to 4 times: for a dark room
    // Each filter also lets through some of the other two colours, which makes a balanced picture pale. No measured table is known for
    // this sensor; this is a usual one for such filters with colours a quarter stronger on top (photos were still washed out
    // with the plain one, a14-usb-68), in 64ths, and each line adds up to 64, so grey stays grey.
    static constexpr int32_t kMix[3][3] = {{124, -45, -15}, {-28, 116, -24}, {-8, -52, 124}};
    // For the exposure a block counts at most as twice the level that is aimed at: a lamp in the picture is as bright as it likes, and
    // must not make the room and the face dark (a14-usb-67).
    static constexpr uint32_t kMeterTop = 320;
    uint8_t curve[kTopLevel + 1];

    constexpr CamColour() : curve() {
        // Halfway between a square root and a cube root, which is close to a screen's own curve (a power of 1/2.4) and lifts shadows
        // more than the square root alone did, and a quarter of the way to an S over it: the middle steeper, as cameras do.
        for (uint32_t v = 0; v <= kTopLevel; ++v) {
            const uint64_t square = uint64_t(v) * 65025 / kTopLevel, cube = uint64_t(v) * 16581375 / kTopLevel;
            uint32_t root = 0, third = 0;
            while (uint64_t(root + 1) * (root + 1) <= square) ++root;
            while (uint64_t(third + 1) * (third + 1) * (third + 1) <= cube) ++third;
            const uint32_t bent = (root + third + 1) / 2;
            const uint32_t s = bent * bent * (765 - 2 * bent) / 65025;
            curve[v] = uint8_t((3 * bent + s + 2) / 4);
        }
    }
    static uint32_t point(const volatile uint8_t *raw, uint32_t x, uint32_t y) {
        const volatile uint8_t *five = raw + y * kStride + x / 4 * 5;
        const uint32_t v = uint32_t(five[x & 3]) << 2 | (five[4] >> (2 * (x & 3)) & 3);
        return v > kBlack ? v - kBlack : 0;
    }
    // Every 16th block of four points in every 16th pair of lines.
    static CamLevels levels(const volatile uint8_t *raw) {
        uint64_t red = 0, green = 0, blue = 0, meter = 0;
        uint32_t clipped = 0, blocks = 0, usable = 0, weights = 0;
        uint16_t dark[64] = {};     // how many blocks have a green level of 4 x index; the last one takes the rest
        for (uint32_t y = kTop; y < kTop + kOutHeight; y += 32) {
            const bool midY = y >= kTop + kOutHeight / 4 && y < kTop + kOutHeight * 3 / 4;
            for (uint32_t x = kLeft; x < kLeft + kOutWidth; x += 32) {
                const uint32_t g0 = point(raw, x, y), b = point(raw, x + 1, y), r = point(raw, x, y + 1), g1 = point(raw, x + 1, y + 1);
                const uint32_t g = (g0 + g1) / 2, most = r > b ? (r > g0 ? r : g0) > g1 ? (r > g0 ? r : g0) : g1 : (b > g0 ? b : g0) > g1 ? (b > g0 ? b : g0) : g1;
                const uint32_t weight = midY && x >= kLeft + kOutWidth / 4 && x < kLeft + kOutWidth * 3 / 4 ? 8 : 1;
                meter += (g > kMeterTop ? kMeterTop : g) * weight;
                weights += weight;
                clipped += most >= kTopLevel - 4;
                ++dark[g / 4 < 63 ? g / 4 : 63];
                ++blocks;
                // Close to the top a point no longer follows the light, and the colours part.
                if (most >= kTopLevel * 7 / 8 || g < 8) continue;
                red += r;
                green += g;
                blue += b;
                ++usable;
            }
        }
        CamLevels now;
        now.clipped = clipped * 1000 / blocks;
        now.meter = uint32_t(meter / weights);
        for (uint32_t i = 0, below = 0; i < 64; ++i) {
            below += dark[i];
            if (below * 50 >= blocks) { now.floor = i * 4; break; }
        }
        if (usable * 16 >= blocks) {
            now.red = uint32_t(red / usable);
            now.green = uint32_t(green / usable);
            now.blue = uint32_t(blue / usable);
        }
        return now;
    }
    // Moves the balance a quarter of the way towards what makes this picture's average grey. No colour is turned down: under warm light
    // green and blue go up instead of red down, so that bright points stay white.
    void balance(const CamLevels &now) {
        if (now.green < 16 || now.red < 4 || now.blue < 4) return;      // too dark to tell
        uint32_t want[3] = {now.green * 256 / now.red, 256, now.green * 256 / now.blue};
        const uint32_t least = want[0] < want[2] ? (want[0] < 256 ? want[0] : 256) : (want[2] < 256 ? want[2] : 256);
        uint32_t *gains[3] = {&redGain, &greenGain, &blueGain};
        for (unsigned i = 0; i < 3; ++i) {
            uint32_t w = want[i] * 256 / (least ? least : 1);
            if (w > 1024) w = 1024;
            *gains[i] = (*gains[i] * 3 + w + 2) / 4;
        }
    }
    // A bright lamp in the picture lays stray light over all of it, and nothing is black any more. Three quarters of what the darkest
    // things read above kDarkThings is taken off, but never more than 48 or a quarter of the meter's level: a picture of a white wall
    // has no black in it. Up to kDarkThings the darkest things are taken to be just that, dark things: with a clean glass over the
    // camera they read 4 to 8, and taking that off made dark parts darker and redder than in Windows' picture (a14-usb-73).
    static constexpr uint32_t kDarkThings = 8;
    void darken(const CamLevels &now) {
        uint32_t want = now.floor > kDarkThings ? (now.floor - kDarkThings) * 3 / 4 : 0;
        if (want > 48) want = 48;
        if (want > now.meter / 4) want = now.meter / 4;
        shade = (shade * 3 + want + 2) / 4;
    }
    // green: the picture's mean green level. atMost: the sensor's time and gain are at their ends, so only this can make it brighter.
    // Moves a quarter of the way, like the balance.
    void brighten(uint32_t green, uint32_t aim, bool atMost) {
        uint32_t want = 256;
        if (atMost && green < aim) want = green ? aim * 256 / green : 1024;
        if (want > 1024) want = 1024;
        lift = (lift * 3 + want + 2) / 4;
    }
    // How warm the light is: how much more blue has to be multiplied than red, in 256ths over 1, 0 to 256. Daylight is 0; a warm room
    // lamp was about 225 (red 315, blue 593, a14-usb-70). A room under such a lamp balanced all the way to grey looks cold, and skin in
    // it pink to purple (a14-usb-71). Windows' picture from this camera, under the same lamp, has a white surface at 161/145/120 of
    // 255. Before the colour table that is red 1.12 and blue 0.835 times green, and these two give
    // it under that lamp: red gets warm/kWarmRed more, blue warm/kWarmBlue less.
    static constexpr int32_t kWarmRed = 1920, kWarmBlue = 1408;
    uint32_t warmth() const {
        const uint32_t ratio = blueGain * 256 / (redGain ? redGain : 1);
        return ratio <= 256 ? 0 : ratio >= 512 ? 256 : ratio - 256;
    }
    // Colour grain, as a level: how far a point's colour is from the colour around it, on average, in the last picture. convert() measures
    // it and the caller keeps it here; the next picture's colours are pulled to their surroundings by at most 5 times it (a14-usb-69: "strong
    // coloured grain in dark parts"). In good light it is near 0 and nothing is changed.
    uint32_t grain = 0;
    static constexpr uint32_t kGrainMost = 16;

    // points: room for kRawBytes, used on the way. out: kOutBytes. Gives the colour grain of this picture, for `grain`.
    // past: nothing, or room for kPastBytes that the caller keeps from one picture to the next (and clears before the first): the
    // brightness of every point of the picture before. With it, a point's brightness moves a quarter of the way from where it was to
    // where it is now, which takes out most of the brightness grain where nothing moves (Windows' picture from this camera has a fifth
    // of our grain on a wall). Where something moves, the brightness is off by at most a limit that goes by the grain: half the
    // colour limit, and more for bright points, which have more grain.
    static constexpr uint32_t kPastBytes = kOutWidth * kOutHeight * 2;
    uint32_t convert(const volatile uint8_t *raw, uint16_t *points, uint8_t *out, int16_t *past = nullptr) const {
        for (uint32_t y = 0; y < kHeight; ++y) {
            const volatile uint8_t *five = raw + y * kStride;
            uint16_t *line = points + y * kWidth;
            for (uint32_t x = 0; x < kWidth; x += 4, five += 5) {
                const uint32_t low = five[4];
                for (uint32_t i = 0; i < 4; ++i) {
                    const uint32_t v = uint32_t(five[i]) << 2 | (low >> (2 * i) & 3);
                    line[x + i] = uint16_t(v);
                }
            }
        }
        const uint32_t warm = warmth();
        // In the dark a point is black with noise on it, as often below the black level as above. Cut off at black there, the noise
        // that is left reads as light, and red and blue, which are multiplied more than green, came out stronger: dark parts went
        // purple (a14-usb-70). So values stay signed all the way, the noise averages out over neighbours and in the colour smoothing,
        // and only the finished colour is cut off at black.
        const int32_t red = int32_t((redGain * (kWarmRed + warm) / kWarmRed) * lift >> 8), green = int32_t(greenGain * lift >> 8);
        const int32_t blue = int32_t((blueGain * (kWarmBlue - warm) / kWarmBlue) * lift >> 8);
        // Stray light has the lamp's colour, so it is grey once the picture is balanced, and it is taken off there. Taken off the raw
        // points, the same amount cost the weakest colour the most: under warm light the shadows went yellow (a14-usb-69). The warmth
        // is a colour of the finished picture, so the stray light, which is taken off before it, is scaled the same way.
        const int32_t stray = int32_t(shade) * green >> 8;
        const int32_t strayRed = stray * int32_t(kWarmRed + warm) / kWarmRed, strayBlue = stray * int32_t(kWarmBlue - warm) / kWarmBlue;
        // What is taken off a point after its gain: the black level times the gain, and the stray light.
        const int32_t redLess = (int32_t(kBlack) * red >> 8) + strayRed, greenLess = (int32_t(kBlack) * green >> 8) + stray;
        const int32_t blueLess = (int32_t(kBlack) * blue >> 8) + strayBlue;
        // Noise never goes as far below black as kUnder; the limit keeps the colour differences, in 16ths, in 16 bits.
        constexpr int32_t kUnder = 256, kMost = int32_t(kTopLevel);
        static_assert((kTopLevel + kUnder) * 16 < 32768);
        // Colour grain is smoothed on blocks of four by four points (four red, eight green, four blue), which costs a sixteenth of
        // doing it on points. The picture's first line needs only the sensor's line above it, so the sensor's lines 0 to 3 are free once
        // they are unpacked (kTop is 6): they hold a line of blocks' two colour differences (red and blue against the brightness, in
        // 16ths), which become the colour around each block, and the two smoothed differences that are carried from one line of blocks
        // to the next.
        static_assert(kTop >= 5 && !(kTop & 1) && !(kLeft & 1) && !(kOutWidth & 3) && !(kOutHeight & 3) && kTop + kOutHeight + 3 <= kHeight);
        constexpr uint32_t kBlocks = kOutWidth / 4;
        int16_t *const redOff = reinterpret_cast<int16_t *>(points), *const blueOff = redOff + kWidth;
        int16_t *const redKept = blueOff + kWidth, *const blueKept = redKept + kWidth;
        // A block's mean has half the grain of a point, so the limit for a point is 5 times the measure.
        const int32_t grainNow = int32_t(grain > kGrainMost ? kGrainMost : grain), most = grainNow * 5, calm = most / 2;
        // The colour table on brightness and the two differences: with red = l + ro, blue = l + bo and green = l - (ro + bo) / 2, a
        // line a, b, c of the table (which adds up to 64) gives l + ((2a - b) ro + (2c - b) bo) / 128. Two multiplications a colour
        // instead of three, and the smoothing works on ro and bo anyway.
        const int32_t redByRed = 2 * kMix[0][0] - kMix[0][1], redByBlue = 2 * kMix[0][2] - kMix[0][1];
        const int32_t greenByRed = 2 * kMix[1][0] - kMix[1][1], greenByBlue = 2 * kMix[1][2] - kMix[1][1];
        const int32_t blueByRed = 2 * kMix[2][0] - kMix[2][1], blueByBlue = 2 * kMix[2][2] - kMix[2][1];
        const uint8_t *const bend = curve;
        // One point: r, g, b are the sensor's values there, block is its block in the line of blocks.
        const auto put = [=](int32_t r, int32_t g, int32_t b, uint32_t block, uint8_t *to, int16_t *was) __attribute__((always_inline)) {
            r = (r * red >> 8) - redLess;
            g = (g * green >> 8) - greenLess;
            b = (b * blue >> 8) - blueLess;
            r = r > kMost ? kMost : r;
            g = g > kMost ? kMost : g;
            b = b > kMost ? kMost : b;
            int32_t l = (r + 2 * g + b) >> 2;
            int32_t ro = r - l, bo = b - l;
            if (was) {
                // Three quarters of the way back to where it was, but no further than the limit.
                const int32_t limit = calm + ((l > 0 ? l : 0) * grainNow >> 7);
                int32_t back = (3 * (*was - l) + 2) >> 2;
                back = back > limit ? limit : back < -limit ? -limit : back;
                l += back;
                *was = int16_t(l);
            }
            // The point's colour moves to the colour around it, by `most` at most, so the edge between two things keeps nearly all of
            // its step. The brightness stays.
            int32_t redMove = redOff[block] - ro, blueMove = blueOff[block] - bo;
            redMove = redMove > most ? most : redMove < -most ? -most : redMove;
            blueMove = blueMove > most ? most : blueMove < -most ? -most : blueMove;
            ro += redMove;
            bo += blueMove;
            int32_t v = l + ((blueByRed * ro + blueByBlue * bo) >> 7);
            to[0] = bend[v < 0 ? 0 : v > kMost ? kMost : v];
            v = l + ((greenByRed * ro + greenByBlue * bo) >> 7);
            to[1] = bend[v < 0 ? 0 : v > kMost ? kMost : v];
            v = l + ((redByRed * ro + redByBlue * bo) >> 7);
            to[2] = bend[v < 0 ? 0 : v > kMost ? kMost : v];
            to[3] = 255;
        };
        uint32_t rough = 0, counted = 0;
        for (uint32_t oy = 0; oy < kOutHeight; ++oy) {
            const uint32_t y = oy + kTop;
            const uint16_t *at = points + y * kWidth + kLeft, *up = at - kWidth, *down = at + kWidth;
            if (!(oy & 3)) {
                // Along the line from the left and down the picture ...
                const uint16_t *third = down + kWidth, *fourth = third + kWidth;     // green blue, red green, and the same again
                int32_t redRun = 0, blueRun = 0;
                for (uint32_t i = 0; i < kBlocks; ++i) {
                    const uint16_t *c = at + 4 * i, *d = down + 4 * i, *e = third + 4 * i, *f = fourth + 4 * i;
                    int32_t r = (int32_t(d[0] + d[2] + f[0] + f[2]) * red >> 10) - redLess;
                    int32_t g = (int32_t(c[0] + c[2] + d[1] + d[3] + e[0] + e[2] + f[1] + f[3]) * green >> 11) - greenLess;
                    int32_t b = (int32_t(c[1] + c[3] + e[1] + e[3]) * blue >> 10) - blueLess;
                    r = r > kMost ? kMost : r < -kUnder ? -kUnder : r;
                    g = g > kMost ? kMost : g < -kUnder ? -kUnder : g;
                    b = b > kMost ? kMost : b < -kUnder ? -kUnder : b;
                    const int32_t l = (r + 2 * g + b) >> 2, ro = (r - l) * 16, bo = (b - l) * 16;
                    redOff[i] = int16_t(ro);
                    blueOff[i] = int16_t(bo);
                    if (!i) { redRun = ro; blueRun = bo; }
                    redRun += (ro - redRun + 1) >> 1;
                    blueRun += (bo - blueRun + 1) >> 1;
                    if (!oy) { redKept[i] = int16_t(redRun); blueKept[i] = int16_t(blueRun); }
                    else {
                        redKept[i] = int16_t(redKept[i] + ((redRun - redKept[i] + 1) >> 1));
                        blueKept[i] = int16_t(blueKept[i] + ((blueRun - blueKept[i] + 1) >> 1));
                    }
                }
                // ... then from the right. What is kept is the colour around each block.
                redRun = redKept[kBlocks - 1];
                blueRun = blueKept[kBlocks - 1];
                for (uint32_t i = kBlocks; i-- > 0;) {
                    redRun += (redKept[i] - redRun + 1) >> 1;
                    blueRun += (blueKept[i] - blueRun + 1) >> 1;
                    if (!(i & 1) && !(oy & 4)) {
                        // The larger of the two, since the colour that is multiplied more has more of it. A step of four times the
                        // limit is an edge between two things, not grain.
                        const int32_t redFar = redRun - redOff[i], blueFar = blueRun - blueOff[i];
                        const uint32_t redSize = uint32_t(redFar < 0 ? -redFar : redFar), blueSize = uint32_t(blueFar < 0 ? -blueFar : blueFar);
                        const uint32_t far = redSize > blueSize ? redSize : blueSize;
                        if (far < kGrainMost * 64) { rough += far; ++counted; }
                    }
                    redOff[i] = int16_t((redRun + 8) >> 4);
                    blueOff[i] = int16_t((blueRun + 8) >> 4);
                }
            }
            // Two points at a time, so each takes only the neighbours that its place in the filter needs. Every point has all its
            // neighbours: the picture is cut from inside the sensor's.
            uint8_t *to = out + oy * kOutWidth * 4;
            int16_t *const was = past ? past + oy * kOutWidth : nullptr;
            if (!(y & 1)) {
                // Green, then blue (kLeft is even); red is above and below.
                for (uint32_t x = 0; x < kOutWidth; x += 2, to += 8) {
                    const uint16_t *c = at + x, *u = up + x, *d = down + x;
                    const int32_t above = u[0] + d[0];
                    put(above >> 1, c[0], (c[-1] + c[1]) >> 1, x >> 2, to, was ? was + x : nullptr);
                    put((above + u[2] + d[2]) >> 2, (c[0] + c[2] + u[1] + d[1]) >> 2, c[1], x >> 2, to + 4, was ? was + x + 1 : nullptr);
                }
            } else {
                // Red, then green; blue is above and below.
                for (uint32_t x = 0; x < kOutWidth; x += 2, to += 8) {
                    const uint16_t *c = at + x, *u = up + x, *d = down + x;
                    const int32_t above = u[1] + d[1];
                    put(c[0], (c[-1] + c[1] + u[0] + d[0]) >> 2, (u[-1] + d[-1] + above) >> 2, x >> 2, to, was ? was + x : nullptr);
                    put((c[0] + c[2]) >> 1, c[1], above >> 1, x >> 2, to + 4, was ? was + x + 1 : nullptr);
                }
            }
        }
        return counted ? (rough / counted + 8) / 16 : 0;
    }
};

}  // namespace a14
