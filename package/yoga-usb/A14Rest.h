// SPDX-License-Identifier: BSD-2-Clause-Patent
// What can go off besides the cores: the stream of pictures to the panel while the laptop sleeps, and the parts of the chip that the firmware
// leaves on and nothing here uses. After Linux: dp_ctrl.c and dpu_hw_intf.c (the stream), gcc-x1e80100.c and gdsc.c (the parts), and
// github.com/brittosaji19/asus-zenbook-a14-linux, fixes/socsleep, which found the unused parts on this laptop.
// No kernel dependencies: tests/a14-rest.cpp runs it against a model. Io: read(address), write(address, value), delay(us).
#pragma once
#include <stdint.h>

namespace a14 {

// The ways, a sum. All are off until someone asks for them (sysctl kern.a14_rest) and that is kept on the drive.
constexpr uint32_t kRestDrive = 1, kRestStream = 2, kRestParts = 4;
// In a sleep only: the last core with its whole cluster, and the GPU at its lowest clock (A14CpuPower.cpp); the GPU off (YogaAdrenoRuntime.cpp).
constexpr uint32_t kRestCores = 8, kRestGpu = 16;
// The link to an HDMI screen in a sleep (A14Hdmi.cpp). The screen then goes to its own standby.
constexpr uint32_t kRestHdmi = 32, kRestAll = 63;

// The panel is on DisplayPort controller 3 and INTF_5. The link stays trained and sends its idle pattern, so nothing has to be negotiated
// after the wake. The supplies, the display's voltage and its bus stay as they are.
template<class Io>
class PanelStream {
    static constexpr uint32_t kClocks = 0x0af00000, kOut = 0x0ae3a000, kLink = 0x0aea0400;
    static constexpr uint32_t kState = kLink + 4, kReady = kLink + 0x40;
    static constexpr uint32_t kPushIdle = 1u << 8, kSendVideo = 1u << 7, kFrameUs = 17000;
    Io &io;

    void wait(uint32_t us) const { for (; us > 1000; us -= 1000) io.delay(1000); io.delay(us); }
    bool send() const {
        io.write(kState, 0);
        io.delay(200);
        io.write(kState, kSendVideo);
        for (unsigned ms = 0; ms < 100; ++ms) {
            if (io.read(kReady) & 1) return true;
            io.delay(1000);
        }
        return false;
    }

public:
    enum Result : uint8_t { Nothing, Stopped, Shown, ShownLate, Dark };
    Result last = Nothing;
    explicit constexpr PanelStream(Io &i) : io(i) {}

    // Only a stream that runs as the firmware started it. A register of a block without a clock never answers.
    bool runs() const {
        if (!(io.read(kClocks + 0x9000) >> 31)) return false;
        if ((io.read(kClocks + 0x80a8) | io.read(kClocks + 0x800c)) >> 31) return false;
        return io.read(kOut) & 1 && io.read(kLink) & 1;
    }
    // The picture is black in memory already. It needs a refresh to get to the panel.
    bool stop() {
        last = Nothing;
        if (!runs()) return false;
        wait(kFrameUs);
        io.write(kState, kPushIdle);
        wait(kFrameUs);
        io.write(kOut, 0);
        wait(kFrameUs);
        last = Stopped;
        return true;
    }
    void start() {
        if (last != Stopped) return;
        io.write(kOut, 1);
        wait(2000);
        last = Shown;
        if (send()) return;
        // Once more, after the reset of the link's sending side that Linux makes before it trains.
        const uint32_t control = io.read(kLink) & ~3u;
        for (unsigned i = 0; i < 4; ++i) io.write(kLink, control | (i == 1 ? 2 : i == 3 ? 1 : 0));
        last = send() ? ShownLate : Dark;
    }
};

// Linux names, all in the global clock controller. The A14 has no UFS, the USB 2 controller has no socket, and of the third USB-C port only
// the PHY is used, by HDMI. Its power and its clocks (0xa3024, 0xa2060 to 0xa2074) are not in here.
// Linux never cuts the power of a USB controller (PWRSTS_RET_ON), only its clocks, so the same is done here.
struct UnusedPart { const char *name; uint32_t domain; bool cut; uint32_t clocks[6]; };
constexpr UnusedPart kUnusedParts[] = {
    {"UFS", 0x77004, true, {0x770e4, 0x77018, 0x77074, 0x770b0, 0x77068, 0x77024}},
    {"UFS PHY", 0x9e000, true, {}},
    {"USB 2", 0x29004, false, {0x29018, 0x29028, 0x29024}},
    {"third USB 3", 0xa2004, false, {0xa2090, 0xa208c, 0xa2018, 0xa2028, 0xa2024}},
};
constexpr uint32_t kGcc = 0x00100000;

// How many clocks were on and are off now, and 16 more when the power went off too.
template<class Io> uint32_t partOff(Io &io, const UnusedPart &part) {
    const uint32_t at = kGcc + part.domain;
    if (!(io.read(at) >> 31)) return 0;
    uint32_t done = 0;
    for (uint32_t clock : part.clocks) {
        if (!clock || !(io.read(kGcc + clock) & 1)) continue;
        io.write(kGcc + clock, io.read(kGcc + clock) & ~1u);
        ++done;
    }
    if (!part.cut) return done;
    io.delay(100);
    io.write(at, io.read(at) | 1);
    for (unsigned i = 0; i < 100 && io.read(at) >> 31; ++i) io.delay(50);
    return io.read(at) >> 31 ? done : done + 16;
}

// The power switches of the global clock controller, for a list in the log of what is on.
constexpr uint32_t kGccDomains[] = {
    0xa0004, 0x2c004, 0x13004, 0x58004, 0x3e000, 0x6b004, 0x6c000, 0x2f004, 0x30000, 0x8e000, 0x31004, 0x8d004, 0x9e000, 0x77004,
    0x29004, 0x17004, 0x39004, 0xa1004, 0xa2004, 0x1900c, 0x5400c, 0x9f004, 0x2b004, 0x11004, 0x50024, 0x2a024, 0xa3024};

}  // namespace a14
