#!/usr/bin/env python3
"""Pack the kit that makes the Data seed and the empty security partition on a Mac.

    cd UniXNU && ../UniXNU-zenbook-a14/tools/pack-mac-seeds.py OUTPUT.zip

The kit holds scripts and the key of Apple's system image, which tools/usb-root (Go) gets from Apple: no Apple files.
tools/mac-seeds/make-seeds.sh runs it.
"""
import hashlib
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

DEVICE = Path(__file__).resolve().parents[1]
ISC_URL = ('https://raw.githubusercontent.com/CrossDarwin/macOS-ForSheng/'
           'ca57db73c066162323e77156a9f0f1d72b1de4ff/scripts/prepare_qemu_isc.py')
ISC_SHA256 = '2c74e18057449e92e51afa670dfd84e73ba6e1e5f99eedf9985f50807cc44410'
UNIXNU_FILES = ('scripts/make-macos-data-seed.py', 'scripts/macos_account.py', 'scripts/seed-data-grow.py',
                'drivers/DarwinBoot/Test/packed_ramdisk.py')


def main(output):
    root = Path.cwd()
    files = {name: (root / name).read_bytes() for name in UNIXNU_FILES}
    with urllib.request.urlopen(ISC_URL, timeout=45) as response:
        formatter = response.read()
    if hashlib.sha256(formatter).hexdigest() != ISC_SHA256:
        raise ValueError('prepare_qemu_isc.py differs from its pin')
    files['scripts/prepare_qemu_isc.py'] = formatter
    # yoga_seed_builder() edits scripts/make-macos-data-seed.py of the current directory into a new file beside it.
    ci = runpy.run_path(str(DEVICE / 'tools/prepare-usb-root-ci.py'))
    with tempfile.TemporaryDirectory() as work:
        scripts = Path(work) / 'scripts'
        scripts.mkdir()
        (scripts / 'make-macos-data-seed.py').write_bytes(files.pop('scripts/make-macos-data-seed.py'))
        os.chdir(work)
        try:
            files['scripts/make-yoga-data-seed.py'] = Path(ci['yoga_seed_builder']()).read_bytes()
        finally:
            os.chdir(root)
    files['make-seeds.sh'] = (DEVICE / 'tools/mac-seeds/make-seeds.sh').read_bytes()
    files['image-key.txt'] = subprocess.run(['go', 'run', '.', '-key', 'OS'], cwd=DEVICE / 'tools/usb-root', check=True,
                                            stdout=subprocess.PIPE).stdout
    with zipfile.ZipFile(output, 'w', zipfile.ZIP_DEFLATED) as kit:
        for name, data in sorted(files.items()):
            kit.writestr('a14-mac-seeds/' + name, data)
    print(f'Wrote {output}')


if __name__ == '__main__':
    main(Path(sys.argv[1]).resolve())
