// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// Looks at the chips that speak USB power delivery for the USB-C ports, without writing to them: the peripheral 0x17 of each power
// controller on the second SPMI bus (the SMB2360s; registers as in Linux's qcom_pmic_typec_pdphy.c, and the charging firmware's own
// routines use the same base). Reads go through the arbiter's observer, version 7, as for the power key (A14PowerButton.h) and the
// USB repeater (A14UsbPower.h). The charging firmware owns these chips; this only tells what it left in them.
//
// Why: in a14-usb-51 a charger that speaks revision 3.0 did not take the first receipt for its offer in four of five tries, and always
// took the second, 2 ms later. The receipt is made by the chip itself, from the role and revision in its register 0x40, and the firmware
// writes that register again half a millisecond after the offer. After a charger was refused, the firmware set that register BEFORE it
// turned the receiver on again and not after, and those rounds failed 168 times of 168. So the question for the log is what the chip
// has in 0x40 between the receiver being turned on and the offer, in tries that work and in tries that do not.
//
// a14-usb-61 had the first form of this: four registers, printed when they changed. They never changed in 1750 s, not even when a charger
// was accepted, the port that feeds the USB drive read as a sink, and one of the three chips did not answer. So it is not known which
// chip is which port, or whether the values are live. This form also reads the Type-C part of each chip (peripheral 0x15, as in
// qcom_pmic_typec_port.c: what is attached, the state, which way up, power present), which must change with every plug, and the receiver's
// state and size; it prints at every announcement of a port as well, and says why a read failed.
// Io: read(address), write(address, value), delay(us).

namespace a14 {

template<class Io>
struct PdChips {
    static constexpr uint32_t kCore = 0x0c400000, kOwners = 0x0c432000, kWatch = 0x0c440000;
    static constexpr uint32_t kPd = 0x17, kTypeC = 0x15, kMost = 3, kPdRegs = 6, kRegs = 10, kMostLines = 700, kGiveUp = 3, kRetryLooks = 2000;
    // Power delivery: role and revision, on, bytes received, receiver's state, who has its buffer, what is taken.
    // Type-C: as a sink, as a source, the state machine, attached and which way up and power present.
    static constexpr uint8_t kReg[kRegs] = {0x40, 0x46, 0x48, 0x4a, 0x4b, 0x4c, 0x06, 0x08, 0x09, 0x0b};
    struct Reading {
        uint8_t byte[kRegs] = {};
        uint16_t failed = 0;        // one bit for each register
        uint8_t why = 0;            // the arbiter's status of the last failure: 2 failed, 4 denied, 8 dropped, 0 no answer in time
        bool same(const Reading &o) const {
            for (uint32_t r = 0; r < kRegs; ++r) if (byte[r] != o.byte[r]) return false;
            return failed == o.failed;
        }
    };
    Io &io;
    uint32_t chips = 0, lines = 0, looks = 0;
    uint32_t place[kMost][2] = {}, device[kMost] = {}, owner[kMost] = {}, failures[kMost] = {};
    bool has[kMost][2] = {}, shown[kMost] = {}, due = false;
    Reading last[kMost] = {};

    explicit constexpr PdChips(Io &hardware) : io(hardware) {}

    uint32_t find() {
        chips = 0;
        if (io.read(kCore) >> 28 != 7) return 0;
        const uint32_t first = io.read(kCore + 4) & 0x7ff, count = io.read(kCore + 8) & 0x7ff;
        for (uint32_t i = first; i < first + count && i < 1024; ++i) {
            const uint32_t id = io.read(kCore + 0x2000 + 4 * i) >> 8 & 0xfff, part = (id & 0xff) == kPd ? 0 : (id & 0xff) == kTypeC ? 1 : 2;
            if (part > 1) continue;
            uint32_t c = 0;
            while (c < chips && device[c] != id >> 8) ++c;
            if (c == kMost) continue;
            if (c == chips) {
                device[c] = id >> 8;
                has[c][0] = has[c][1] = shown[c] = false;
                failures[c] = 0;
                ++chips;
            }
            if (has[c][part]) continue;
            has[c][part] = true;
            place[c][part] = i;
            if (!part) owner[c] = io.read(kOwners + 4 * (i - first)) & 7;
        }
        return chips;
    }
    // A register's byte, or minus the arbiter's status (minus 16 for no answer in time).
    int get(uint32_t at, uint32_t reg) {
        io.write(at, 1u << 27 | reg << 4);
        for (unsigned i = 0; i < 100; ++i) {
            const uint32_t state = io.read(at + 8);
            if (state) return state == 1 ? int(io.read(at + 0x18) & 0xff) : -int(state & 15);
            io.delay(5);
        }
        return -16;
    }
    // Print every chip at its next look, changed or not.
    void mark() { due = true; }
    // Reads every chip and gives say(device, reading) what changed. A chip that fails three times in a row is left alone for a while.
    template<class Say>
    void look(Say &&say) {
        ++looks;
        const bool all = due;
        due = false;
        for (uint32_t c = 0; c < chips; ++c) {
            if (failures[c] >= kGiveUp && looks % kRetryLooks) continue;
            Reading now;
            for (uint32_t r = 0; r < kRegs; ++r) {
                const uint32_t part = r < kPdRegs ? 0 : 1;
                const int byte = has[c][part] ? get(kWatch + 0x20 * place[c][part], kReg[r]) : -16;
                if (byte >= 0) now.byte[r] = uint8_t(byte);
                else {
                    now.failed |= uint16_t(1u << r);
                    if (has[c][part]) now.why = uint8_t(-byte & 15);
                }
            }
            const uint16_t dead = uint16_t((has[c][0] ? (1u << kPdRegs) - 1 : 0) | (has[c][1] ? ((1u << kRegs) - 1) & ~((1u << kPdRegs) - 1) : 0));
            failures[c] = dead && (now.failed & dead) == dead ? failures[c] + 1 : 0;
            if ((shown[c] && !all && now.same(last[c])) || lines >= kMostLines) continue;
            shown[c] = true;
            last[c] = now;
            ++lines;
            say(device[c], static_cast<const Reading &>(now));
        }
    }
};

}  // namespace a14
