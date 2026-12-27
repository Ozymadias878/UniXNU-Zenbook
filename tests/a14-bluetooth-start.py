#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""a14-bluetooth-start.py MODULE FIRMWARE: tests/a14-bluetooth.cpp with the driver module and the chip's real firmware files.

MODULE is the checkout that A14_BLUETOOTH_MODULE names, FIRMWARE the folder with hpbtfw21.tlv and its like. The chip is a model."""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
module, firmware = (Path(a).resolve() for a in sys.argv[1:])
with tempfile.TemporaryDirectory() as folder:
    out = Path(folder)
    include = [flag for path in runpy.run_path(str(root / 'scripts/build-a14-bluetooth.py'))['prepare'](module, out) for flag in ('-I', str(path))]
    checks = ['-g', '-O1', '-fsanitize=address,undefined']
    objects = []
    for name in ('qbt_core', 'qbt_linux', 'btqca'):
        objects.append(out / f'{name}.o')
        subprocess.run(['gcc', '-std=gnu11', *checks, *include, '-c', out / f'{name}.c', '-o', objects[-1]], check=True)
    subprocess.run(['g++', '-std=c++20', *checks, '-DA14_BT_START', *include, '-I', root / 'package/a14-bluetooth',
                    root / 'tests/a14-bluetooth.cpp', *objects, '-o', out / 'test'], check=True)
    subprocess.run([out / 'test', firmware], check=True, timeout=120)
