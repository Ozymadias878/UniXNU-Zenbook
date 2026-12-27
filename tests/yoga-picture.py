#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare QEMU's screen after the display test (package/yoga-usb/YogaSwapTest.h) with the picture that the test drew.

    tests/yoga-picture.py SCREEN.ppm [RIGHT DOWN]        (QEMU monitor: screendump SCREEN.ppm)

RIGHT and DOWN are by how many pixels the kernel had moved the picture: "Yoga swap test: moved N times, now by RIGHT,DOWN".

The kernel checks the same pixels in its own memory. This checks what a screen makes of them."""
import sys

STEP = 5    # the last of six pictures

data = open(sys.argv[1], 'rb').read()
magic, w, h, most = data.split(None, 4)[:4]
w, h = int(w), int(h)
right, down = map(int, sys.argv[2:4]) if len(sys.argv) > 3 else (0, 0)
pixels = data[-3 * w * h:]
if magic != b'P6' or most != b'255' or len(pixels) != 3 * w * h:
    sys.exit('not an 8-bit PPM')


def color(x, y):
    x = min(max(x - right, 0), w - 1)
    bar = (x * 8 // w + STEP) & 7
    if y < h * 3 // 4:
        return [255 if bar & bit else 0 for bit in (1, 2, 4)]
    level = 1023 * x // (w - 1)
    return [level // 4, (1023 - level) // 4, (level * 3 & 1023) // 4]


rows = [b''.join(bytes(color(x, y)) for x in range(w)) for y in (0, h - 1)]
wrong = 0
for y in range(h):
    row = pixels[3 * w * y:3 * w * (y + 1)]
    want = rows[min(max(y - down, 0), h - 1) >= h * 3 // 4]
    wrong += sum(row[i:i + 3] != want[i:i + 3] for i in range(0, 3 * w, 3))
print(f'{w}x{h}: {wrong} of {w * h} pixels are wrong')
sys.exit(1 if wrong else 0)
