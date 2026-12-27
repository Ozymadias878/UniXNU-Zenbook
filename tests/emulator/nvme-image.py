#!/usr/bin/env python3
"""Makes the drive for the emulator test of package/a14-nvme (docs/linux-build.md): a GPT disk like that of a Windows laptop, with an EFI
partition, Microsoft's reserved one and a data partition. Every 512 bytes of the last hold a mark and their own number, so that a read from
the wrong place shows. usage: nvme-image.py IMAGE [BLOCK-SIZE]"""
import struct
import sys
import uuid
import zlib

MEGABYTES = 128
MARK = 0x454d564e34314120       # kTestMark in A14NvmeTest.h


def main():
    path, size = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 512
    blocks = (MEGABYTES << 20) // size
    first, last = (1 << 20) // size, blocks - (1 << 20) // size - 1
    at = lambda megabytes: (megabytes << 20) // size
    parts = [('c12a7328-f81f-11d2-ba4b-00a0c93ec93b', first, at(9) - 1, 'EFI system partition'),
             ('e3c9e316-0b5c-4db8-817d-f92df00215ae', at(9), at(12) - 1, 'Microsoft reserved partition'),
             ('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7', at(12), last, 'Basic data partition')]
    table = b''.join(struct.pack('<16s16sQQQ72s', uuid.UUID(kind).bytes_le, uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le, a, b, 0,
                                 name.encode('utf-16le')) for kind, a, b, name in parts).ljust(16384, b'\0')
    span = 16384 // size

    def header(own, other, entries):
        fields = lambda crc: struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, crc, 0, own, other, 2 + span, blocks - span - 2,
                                         uuid.uuid5(uuid.NAMESPACE_DNS, 'disk').bytes_le, entries, 128, 128, zlib.crc32(table))
        return fields(zlib.crc32(fields(0))).ljust(size, b'\0')

    protective = (bytes(446) + struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xee, b'\xff\xff\xff', 1, blocks - 1)).ljust(510, b'\0') + b'\x55\xaa'
    with open(path, 'wb') as image:
        image.write(protective.ljust(size, b'\0') + header(1, blocks - 1, 2) + table)
        # First sectors that the driver has to name in its log: FAT and BitLocker.
        image.seek(parts[0][1] * size + 82)
        image.write(b'FAT32   ')
        image.seek(parts[1][1] * size + 3)
        image.write(b'-FVE-FS-')
        image.seek(parts[2][1] * size)
        middle = bytes(480)
        begin, end = parts[2][1] * size // 512, (last + 1) * size // 512
        for part in range(begin, end, 8192):
            image.write(b''.join(struct.pack('<QQ', MARK, n) + middle[:480] + struct.pack('<QQ', 0, ~n & (1 << 64) - 1)
                                 for n in range(part, min(part + 8192, end))))
        image.seek((blocks - span - 1) * size)
        image.write(table + header(blocks - 1, 1, blocks - span - 1))


main()
