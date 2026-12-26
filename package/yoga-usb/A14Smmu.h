// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Lets a device reach the memory at its physical addresses, through the SMMU (0x15000000) that the firmware looks after. The way in is
// the one of Linux's arm-smmu-qcom.c, and of UniXNU-sheng SmmuBypass.h: this firmware does not take "let through" for a stream, so the
// stream goes to the last context bank, which translates nothing. The stream's target is written before what it matches.
// Io: read(reg), write(reg, value).
namespace a14 {

enum SmmuAnswer : int { kSmmuDone, kSmmuThere, kSmmuOther, kSmmuOdd, kSmmuFull, kSmmuRefused };

template<class Io>
SmmuAnswer smmuLetThrough(Io &io, uint32_t stream)
{
    const uint32_t id0 = io.read(0x20), id1 = io.read(0x24), pages = 1u << ((id1 >> 28 & 7) + 1), banks = id1 & 0xff;
    // The groups after 128 do not work.
    const uint32_t groups = (id0 & 0xff) < 128 ? id0 & 0xff : 128, bank = banks - 1, control = (pages + bank) << 12;
    if (id1 >> 31 || !(id0 >> 30 & 1) || banks < 2 || banks > 128 || (pages + banks) << 12 > 0x100000) return kSmmuOdd;
    uint32_t room = groups, users = 0;
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t match = io.read(0x800 + 4 * i);
        if (!(match >> 31)) {
            if (room == groups) room = i;
            continue;
        }
        const bool ours = (io.read(0xc00 + 4 * i) & 0x300ff) == bank;
        users += ours;
        // The firmware may have given it a place already.
        if (!((match ^ stream) & 0x7fff & ~(match >> 16))) return ours ? kSmmuThere : kSmmuOther;
    }
    const auto open = [&] { return !io.read(control) && io.read(0x1000 + 4 * bank) == 0x10000 && io.read(0x1800 + 4 * bank) == 1; };
    if (room == groups) return kSmmuFull;
    if (!open()) {
        if (users || io.read(control) & 1) return kSmmuOdd;  // somebody uses it for something else
        io.write(control, 0);
        io.write(0x1800 + 4 * bank, 1);
        io.write(0x1000 + 4 * bank, 0x10000);
        if (!open()) return kSmmuRefused;
    }
    io.write(0xc00 + 4 * room, bank);
    if ((io.read(0xc00 + 4 * room) & 0x300ff) != bank) return kSmmuRefused;
    io.write(0x800 + 4 * room, 1u << 31 | stream);
    return io.read(0x800 + 4 * room) == (1u << 31 | stream) ? kSmmuDone : kSmmuRefused;
}

}  // namespace a14
