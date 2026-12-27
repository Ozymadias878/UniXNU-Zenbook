#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the A14's Bluetooth module: UniXNU/QcaBluetooth, which runs Linux's btqca.c, set up for the A14's chip.

A14_BLUETOOTH_MODULE names a checkout of https://github.com/UniXNU/QcaBluetooth at MODULE_COMMIT. Its tools/prepare-linux.py fetches btqca.c
on the first run. RECIPE is the compile command of one of the kernel's own BSD files. Prints one line "OBJ <path>" per object."""
import json
from pathlib import Path
import runpy
import subprocess
import sys

MODULE_COMMIT = '2e10ce0cb3282d24ba511dc3ac11b9d108ec2073'
ROOT = Path(__file__).resolve().parents[1]
# The module is made for a WCN7850. macOS opens the serial device about when the chip starts, which waits for Wi-Fi: 60 s instead of 30.
EDITS = {
    'qbt_linux.c': [('QCA_WCN7850', 'QCA_WCN6855', 2)],
    'qbt_tty.c': [('"WCN7850 ', '"WCN6855 ', 3), ('timeout={30,0}', 'timeout={60,0}', 3)],
}


def fail(text):
    raise SystemExit('build-a14-bluetooth: ' + text)


def prepare(module, out):
    """The module's sources, with the edits, in `out`. Answers the include directories."""
    commit = subprocess.run(['git', '-C', str(module), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    if commit != MODULE_COMMIT:
        fail(f'{module} is at {commit or "no commit"}, not {MODULE_COMMIT}')
    subprocess.run([sys.executable, module / 'tools/prepare-linux.py'], check=True, stdout=subprocess.DEVNULL)
    out.mkdir(parents=True, exist_ok=True)
    for path in (module / 'src/qbt_core.c', module / 'src/qbt_linux.c', module / 'src/qbt_tty.c', module / 'out/linux/btqca.c'):
        text = path.read_text()
        for old, new, count in EDITS.get(path.name, ()):
            if text.count(old) != count:
                fail(f'{path.name}: {text.count(old)} matches for {old}, not {count}')
            text = text.replace(old, new)
        (out / path.name).write_text(text)
    return [module / name for name in ('include', 'src', 'shim', 'out/linux')]


def main():
    if len(sys.argv) != 4:
        fail('usage: build-a14-bluetooth.py MODULE OUT RECIPE')
    module, out, recipe_path = (Path(a).resolve() for a in sys.argv[1:])
    includes = [flag for path in [*prepare(module, out), ROOT / 'package/a14-bluetooth'] for flag in ('-I', str(path))]
    recipe = json.loads(recipe_path.read_text().strip().rstrip(','))
    to_data = runpy.run_path(str(ROOT / 'scripts/build-a14-wifi.py'))['constants_to_data']
    for source in (*(out / name for name in ('qbt_core.c', 'qbt_linux.c', 'qbt_tty.c', 'btqca.c')), ROOT / 'package/a14-bluetooth/BluetoothFirmware.c'):
        target = out / (source.stem + '.o')
        command = [str(source) if a == recipe['file'] else a for a in recipe['arguments']]
        if str(source) not in command:
            fail('the recipe does not name its source')
        command[command.index('-o') + 1] = str(target)
        subprocess.run([*command, *includes, '-Oz', '-Wno-sign-compare'], check=True, cwd=recipe['directory'])
        to_data(target)
        print(f'OBJ {target}')


if __name__ == '__main__':
    main()
