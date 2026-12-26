// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Waits for the USB-C drive after the audio processor was started again. That processor looks after the USB-C ports, so the drive goes away,
// perhaps only after it has answered a few more times, and comes back. Drive: now() in ms, sleep(ms), read() of something small, which
// starts the controller again when it has to, and restarts(), how often that was. steadyMs:
// when it answered for good. tests/a14-drive-away.cpp has a model of it.
// a14-usb-28: it answered, went away once and stayed after that. So `quiet` is for a drive that has not gone away yet, and `after` for one
// that has. A drive that goes away once more is no loss: the next read waits for it as for any other restart.
template<class Drive>
A14_USB_SMALL bool a14DriveIsBack(Drive &drive, uint32_t &steadyMs, uint32_t limit = 30000, uint32_t quiet = 4000, uint32_t after = 1500)
{
    const uint64_t start = drive.now();
    uint64_t since = 0;
    bool good = false, went = false;
    for (;;) {
        const uint32_t before = drive.restarts();
        const bool answered = drive.read();
        const uint64_t now = drive.now();
        if (!answered || drive.restarts() != before) {
            went = went || good;
            good = false;
        }
        if (answered && !good) {
            good = true;
            since = now;
            steadyMs = uint32_t(now - start);
        }
        if (good && now - since >= (went ? after : quiet)) return true;
        if (now - start >= (good ? 2 * limit : limit)) return false;
        drive.sleep(50);
    }
}
