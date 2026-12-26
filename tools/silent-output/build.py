#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Builds the sound output for the add-on: build.py OUT. UNIXNU_SDKROOT names a macOS SDK; clang and codesign are the ones that build the
Metal bundle (docs/linux-build.md). Prints the CDHash of each part for the trust cache. coreaudiod picks the processor type of the process
that loads it, so the file has both."""
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys

TYPES = {'arm64': (0x0100000c, 0), 'arm64e': (0x0100000c, 0x80000002)}


def code_directory_hash(data):
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if command == 0x1d:
            start, = struct.unpack_from('<I', data, at + 8)
            for i in range(struct.unpack_from('>I', data, start + 8)[0]):
                kind, offset = struct.unpack_from('>II', data, start + 12 + 8 * i)
                blob = data[start + offset:start + offset + struct.unpack_from('>I', data, start + offset + 4)[0]]
                if struct.unpack_from('>I', blob)[0] == 0xfade0c02 and blob[37] == 2:
                    return hashlib.sha256(blob).hexdigest()[:40]
        at += size
    raise SystemExit('no SHA-256 code directory')


def main():
    here, out = Path(__file__).resolve().parent, Path(sys.argv[1])
    out.parent.mkdir(parents=True, exist_ok=True)
    parts = []
    for name, kind in TYPES.items():
        part = out.with_name(out.name + '.' + name)
        subprocess.run(['xcrun', 'clang', '-target', name + '-apple-macos26.0', '-isysroot', os.environ['UNIXNU_SDKROOT'], '-O2', '-Wall', '-Wextra',
                        '-Werror', '-fvisibility=hidden', '-bundle', str(here / 'silent-output.c'), '-framework', 'CoreFoundation', '-framework', 'IOKit', '-o', str(part)],
                       check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--identifier', 'org.unixnu.a14-output', str(part)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        data = part.read_bytes()
        print(name, code_directory_hash(data))
        parts.append((kind, data))
    at, body, table = 0x4000, b'', b''
    for (cpu, sub), data in parts:
        table += struct.pack('>5I', cpu, sub, at + len(body), len(data), 14)
        body += data + bytes(-len(data) % 0x4000)
    out.write_bytes((struct.pack('>2I', 0xcafebabe, len(parts)) + table).ljust(at, b'\0') + body)


if __name__ == '__main__':
    main()
