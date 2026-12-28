#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""a14-bluetooth-ready.py BLUETOOTHD: is a new LE link ready after the device's features reply, whatever both sides can do? And how long may
the rest of a packet take?

BLUETOOTHD is the arm64e program that build-userland.py made with the patches in patches/qcabluetooth. Its own handlers run in Unicorn
(pip install unicorn). Without link-ready.patch the link stays unready when both sides have longer packets or 2M, until the chip sends an
event. Without packet-timer.patch the controller is reset when the second part of a packet is not taken within a second."""
from pathlib import Path
import itertools
import struct
import sys

from unicorn import UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_CPU_ARM64_MAX

FEATURES_REPLY, PHY_CHANGED, LENGTH_CHANGED = 0x100249770, 0x10023ab40, 0x10023a7ac
LINK_READY = 0x100247f48
CONTROLLER_FEATURES = 0x100be18c6
LINK, STACK, END = 0x8000000, 0x7000000, 0x7100000
STATE, CONNECTED, READY = LINK + 0x84, 2, 7
# What the handlers call: the link is valid, no logging, nothing to scale, find the link by its handle.
ANSWERS = {0x1001a3ab4: 1, 0x1000faab0: 0, 0x100237544: 0, 0x1001a3c38: LINK}
ASSERTION, MEMMOVE = 0x100285dec, 0x1008ce774
RECEIVE, RECEIVE_TIMER, RECEIVER = 0x1000d7834, 0x1000d7d10, 0x100badea8
RECEIVER_STATE, RECEIVER_WANTS, WAITS_FOR_PACKET = 0x7fc, 4, 1


def segments(program):
    base = 0
    if program[:4] == b'\xca\xfe\xba\xbe':
        slices = [struct.unpack_from('>5I', program, 8 + 20 * n) for n in range(struct.unpack_from('>I', program, 4)[0])]
        base = next(offset for kind, _, offset, _, _ in slices if kind == 0x100000c)
    at = base + 32
    for _ in range(struct.unpack_from('<I', program, base + 16)[0]):
        command, size = struct.unpack_from('<2I', program, at)
        if command == 0x19:
            address, length, offset, stored = struct.unpack_from('<4Q', program, at + 24)
            if stored:
                yield address, length, program[base + offset:base + offset + stored]
        at += size


class Link:
    def __init__(self, loaded, controller):
        self.ready = 0
        self.timers = []
        self.cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self.cpu.ctl_set_cpu_model(UC_CPU_ARM64_MAX)
        for address, length, data in loaded:
            self.cpu.mem_map(address, (length + 0x3fff) & ~0x3fff)
            self.cpu.mem_write(address, data)
        self.cpu.mem_map(STACK, END - STACK + 0x4000)
        self.cpu.mem_map(LINK, 0x4000)
        self.cpu.mem_write(CONTROLLER_FEATURES, controller)
        self.cpu.mem_write(LINK, struct.pack('<H', 0x40))
        self.cpu.mem_write(STATE, struct.pack('<I', CONNECTED))
        self.cpu.hook_add(UC_HOOK_CODE, self.step)

    def step(self, cpu, address, size, _):
        if address == ASSERTION:
            raise SystemExit('FAIL: assertion in bluetoothd')
        if address == LINK_READY:
            self.ready += 1
            cpu.mem_write(STATE, struct.pack('<I', READY))
        elif address == RECEIVE_TIMER:
            self.timers.append(cpu.reg_read(UC_ARM64_REG_X0))
        elif address == MEMMOVE:
            to, data, count = (cpu.reg_read(UC_ARM64_REG_X0 + n) for n in range(3))
            cpu.mem_write(to, bytes(cpu.mem_read(data, count)))
        elif address in ANSWERS:
            cpu.reg_write(UC_ARM64_REG_X0, ANSWERS[address])
        else:
            return
        cpu.reg_write(UC_ARM64_REG_PC, cpu.reg_read(UC_ARM64_REG_LR))

    def call(self, function, *arguments):
        self.cpu.reg_write(UC_ARM64_REG_SP, END - 0x1000)
        self.cpu.reg_write(UC_ARM64_REG_LR, END)
        for n, value in enumerate(arguments):
            self.cpu.reg_write(UC_ARM64_REG_X0 + n, value)
        self.cpu.emu_start(function, END, count=20000)
        if self.cpu.reg_read(UC_ARM64_REG_PC) != END:
            raise SystemExit('FAIL: a handler did not return')


loaded = list(segments(Path(sys.argv[1]).read_bytes()))
waits = 0
for ours, theirs in itertools.product(itertools.product((0, 1), repeat=2), repeat=2):
    link = Link(loaded, bytes([ours[0] << 5, ours[1]]))
    link.cpu.mem_write(LINK + 0x2000, bytes([0x1d | theirs[0] << 5, theirs[1], 0, 0, 0, 0, 0, 0]))
    link.call(FEATURES_REPLY, 0, LINK, LINK + 0x2000)
    if link.ready != 1:
        waits += 1
        print(f'waits: controller long packets={ours[0]} 2M={ours[1]}, device long packets={theirs[0]} 2M={theirs[1]}')
        continue
    # Changes that come later must neither break the link nor call it ready again.
    link.call(PHY_CHANGED, 0, LINK, 2, 2)
    link.call(LENGTH_CHANGED, 0x40, 251, 2120, 251, 2120)
    if link.ready != 1:
        raise SystemExit('FAIL: ready twice')
if waits:
    raise SystemExit(f'FAIL: {waits} of 16 kinds of link wait for an event')
# The first five bytes of a Command Complete event that is eight bytes long. The timer counts tenths of a second.
receiver = Link(loaded, bytes(2))
receiver.cpu.mem_write(RECEIVER, struct.pack('<Q', LINK))
receiver.cpu.mem_write(LINK + RECEIVER_STATE, struct.pack('<I', WAITS_FOR_PACKET))
receiver.cpu.mem_write(LINK + RECEIVER_WANTS, struct.pack('<H', 5))
receiver.cpu.mem_write(LINK + 0x2000, bytes.fromhex('040e050100'))
receiver.call(RECEIVE, LINK + 0x2000, 5)
if receiver.cpu.reg_read(UC_ARM64_REG_X0) != 3 or len(receiver.timers) != 1:
    raise SystemExit('FAIL: the daemon does not read the packet in two steps')
if receiver.timers[0] < 50:
    raise SystemExit(f'FAIL: {receiver.timers[0] / 10} s for the rest of a packet')
print('a14-bluetooth-ready: PASS')
