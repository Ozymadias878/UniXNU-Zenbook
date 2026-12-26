#!/usr/bin/env python3
"""Prepare the policy inputs on Linux from the pinned IPSW, for tools/build-on-linux.sh.

    prepare-usb-root-linux.py TREE WORK

This does what prepare-usb-root-ci.py does on a Mac, except for two parts:
- The Data seed needs Apple's disk tools. tools/mac-seeds makes it on a Mac.
- codesign does not exist on Linux, so the audit of six system binaries is skipped. The images and trust caches are
  still checked against the same pinned digests.
"""
import hashlib
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import tomllib

# VerifiedRoot's check.py builds a library for this machine with "xcrun clang -dynamiclib". Host clang makes it here.
XCRUN = '''#!/bin/sh
[ "$1" = --sdk ] && [ "$3" = --show-sdk-path ] && { echo /; exit 0; }
[ "$1" = clang ] || { echo "unexpected xcrun use: $*" >&2; exit 1; }
shift
for a in "$@"; do
    shift
    [ "$a" = -dynamiclib ] && set -- "$@" -shared -fPIC || set -- "$@" "$a"
done
exec clang "$@"
'''
WINDOWS = (('OS', 'OS'), ('SystemOS', 'Cryptex1,SystemOS'), ('App', 'Cryptex1,AppOS'))


def sha256(path):
    with path.open('rb') as data:
        return hashlib.file_digest(data, 'sha256').hexdigest()


def plain_images(cache, pins, ipsw):
    """Fetch the three system images and decrypt them. UniXNU reuses NAME.raw.dmg when it matches its pin."""
    images = {}
    for name, component in WINDOWS:
        image = cache / f'{name}.raw.dmg'
        pin = pins[f'{name.lower()}_image_sha256']
        if not image.is_file():
            output = subprocess.check_output(['./unixnu', 'ipsw', 'fetch', component], text=True)
            source = Path(output.strip().splitlines()[-1]).resolve()
            if source.suffix == '.aea':
                with tempfile.TemporaryDirectory(dir=cache) as work:
                    subprocess.run([ipsw, 'fw', 'aea', source, '--output', work], check=True)
                    plain = Path(work) / source.stem
                    if sha256(plain) != pin:
                        raise ValueError(f'{name}: decrypted image differs from the pinned digest')
                    plain.rename(image)
                source.unlink()
            else:
                os.link(source, image)
        if sha256(image) != pin:
            raise ValueError(f'{name}: image differs from the pinned digest')
        images[name] = image
        print(f'{name}: {image} matches its pinned digest', flush=True)
    return images


def main(tree, work):
    ci = runpy.run_path(str(Path(__file__).with_name('prepare-usb-root-ci.py')))
    with Path('profiles/os/macos-27.3-26C5035r/profile.toml').open('rb') as profile:
        pins = tomllib.load(profile)['root']
    ci['prepare_trust'](work)
    images = plain_images(Path('out/ipsw/26C5035r').resolve(), pins, os.environ.get('IPSW', 'ipsw'))
    policies = work / 'yoga-root-policies'
    windows = [arg for name, image in images.items()
               for arg in ('--window', f'{name}={image}:{pins[f"{name.lower()}_volume_uuid"]}')]
    with tempfile.TemporaryDirectory() as shims:
        xcrun = Path(shims) / 'xcrun'
        xcrun.write_text(XCRUN)
        xcrun.chmod(0o755)
        subprocess.run([sys.executable, str(tree / 'scripts/make-root-policies.py'), '--tree', str(tree),
                        '--output', str(policies), *windows], check=True,
                       env=dict(os.environ, PATH=f'{shims}{os.pathsep}{os.environ["PATH"]}'))
    for name, _ in WINDOWS:
        shutil.copyfile(tree / f'build/verified-root-{name}/manifest.bin', policies / name / 'manifest.bin')


if __name__ == '__main__':
    main(*(Path(path).resolve() for path in sys.argv[1:]))
