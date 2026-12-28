// SPDX-License-Identifier: GPL-2.0-only
// What the kernel's camera service (A14CameraService.cpp) and the camera extension (extension/) agree on.
#pragma once
#include <stdint.h>

#define A14_CAMERA_SERVICE "A14CameraService"
// Only a program signed with this may open the service: Apple's own camera extensions carry it, and the system refuses it to others.
#define A14_CAMERA_ENTITLEMENT "com.apple.private.cmio.extension.configuration"

enum : uint32_t {
    kA14CameraStart = 0,        // sensor and light on; answers when pictures come, or with an error
    kA14CameraStop = 1,         // sensor and light off
    kA14CameraNext = 2,         // in: the last number seen. Out: the newest picture's number and its place (0 or 1). Waits up to 250 ms
    kA14CameraWidth = 1920, kA14CameraHeight = 1080,
    kA14CameraPictureBytes = kA14CameraWidth * kA14CameraHeight * 4,    // blue, green, red, 255
    kA14CameraPlaceBytes = (kA14CameraPictureBytes + 0x3fff) & ~0x3fffu,
    kA14CameraMemoryBytes = 2 * kA14CameraPlaceBytes,                   // memory type 0, read-only: two places, written in turn
    kA14CameraPerSecond = 30,
};
