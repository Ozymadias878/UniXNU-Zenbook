#!/usr/bin/env python3
"""tools/backup-mac-data.ps1 against the kernel's own store: copies, restores and damage, with a file in place of the drive.

Needs PowerShell 7 (PWSH names it, otherwise "pwsh") and a C++ compiler. About a minute and 2 GB in the temporary folder.
Not covered: Windows itself (the lock on the drive, Windows PowerShell 5.1).
"""
import os
import re
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
START, BLOCKS = 8000 * 512, 400000
ENV = dict(os.environ, DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1')


def main():
    with tempfile.TemporaryDirectory() as folder:
        here = Path(folder)
        host, drive, anchor, copies = here / 'host', here / 'drive', here / 'anchor', here / 'copies'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O2', '-w', str(ROOT / 'tests/backup-mac-data.cpp'), '-o', str(host)], check=True)
        head = (b'YOGASTR1' + struct.pack('<QQ', START // 512, BLOCKS)).ljust(4096, b'\0')
        anchor.write_bytes(head)

        def empty(path):
            with open(path, 'wb') as f:
                f.truncate(START + BLOCKS * 4096)
                f.seek(START)
                f.write(head)

        def kernel(*args, path=drive):
            subprocess.run([str(host), str(path), *map(str, args)], check=True, stdout=subprocess.DEVNULL)

        def state(path=drive):
            kernel('dump', here / 'out', path=path)
            return (here / 'out').read_text()

        def tool(*args, path=drive, ok=True):
            run = subprocess.run([os.environ.get('PWSH', 'pwsh'), '-NoProfile', '-File', str(ROOT / 'tools/backup-mac-data.ps1'),
                                  '-Folder', str(copies), '-Settings', str(here / 'settings.json'), '-Store', str(anchor), '-Device', str(path), *map(str, args)],
                                 env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            assert (run.returncode == 0) == ok, run.stdout
            return run.stdout

        def names(end):
            return sorted(int(p.stem) for p in copies.glob('*' + end))

        small = ('-KeepFreeGB', '0.1')
        empty(drive)
        states = []
        for n in range(1, 4):
            kernel('fill', n, 30000 if n == 1 else 1500)
            states.append(state())
            tool(*small)
            assert names('.copy') == list(range(1, n + 1))
        tool(*small)
        assert names('.copy') == [1, 2, 3], 'a copy without a change'
        sizes = [(copies / ('%06d.pack' % n)).stat().st_size for n in (1, 2)]
        assert sizes[1] < sizes[0] / 4, 'a copy takes only what changed'
        tool('-Check')
        print('copies: PASS')

        kernel('fill', 4, 1500)
        newest = state()
        tool('-Restore', 1, '-Yes', *small)         # copies the present state first, as number 4
        assert state() == states[0] and names('.copy') == [1, 2, 3, 4]
        tool('-Restore', 4, '-Yes', *small)
        assert state() == newest
        kernel('fill', 5, 1500)                     # the store goes on after a restore
        other = here / 'other'
        empty(other)
        tool('-Restore', 2, '-Yes', '-WithoutCopy', *small, path=other)
        assert state(other) == states[1]
        print('restore: PASS')

        # The drive's newest save is damaged: the one before it is copied, as the kernel would start from it.
        with open(drive, 'r+b') as f:
            saves = [struct.unpack('<Q', (f.seek(START + slot * 4096 + 8), f.read(8))[1])[0] for slot in (1, 2)]
            f.seek(START + (1 + saves.index(max(saves))) * 4096 + 100)
            f.write(b'damage')
        before = state()
        tool(*small)
        tool('-Restore', 0, '-Yes', '-WithoutCopy', *small, path=other)
        assert state(other) == before
        print('damaged save: PASS')

        # A copy that would not fit is refused before anything is written, and says so.
        kernel('fill', 6, 1500)
        had, packs = names('.copy'), names('.pack')
        assert 'GB' in tool('-KeepFreeGB', '90000', ok=False)
        assert names('.copy') == had and names('.pack') == packs
        print('no room: PASS')

        # A pack goes bad on the computer: found, set aside, and the next copy brings the rest again.
        pack = copies / ('%06d.pack' % had[0])
        with open(pack, 'r+b') as f:
            f.seek(pack.stat().st_size // 2)
            byte = f.read(1)
            f.seek(-1, 1)
            f.write(bytes([byte[0] ^ 1]))
        tool('-Check', ok=False)
        now = state()
        tool(*small)
        tool('-Restore', 0, '-Yes', '-WithoutCopy', *small, path=other)
        assert state(other) == now
        print('damaged copy: PASS')

        kernel('fill', 7, 1500)
        now = state()
        tool('-Keep', 2, *small)
        assert len(names('.copy')) == 2
        kernel('fill', 8, 1500)
        now = state()
        tool('-MaxGB', '0.001', *small)             # smaller than one copy: the newest stays all the same
        assert len(names('.copy')) == 1
        tool('-Check')
        tool('-Restore', 0, '-Yes', '-WithoutCopy', *small, path=other)
        assert state(other) == now
        print('limits: PASS')


main()
