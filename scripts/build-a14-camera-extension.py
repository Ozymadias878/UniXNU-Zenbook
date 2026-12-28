#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the camera extension (package/a14-camera/extension) on Linux, as tools/build-gpu-addon.py builds its programs.

    UNIXNU_SDKROOT=.../MacOSX26.5.sdk XNU_TOOLCHAIN_BIN=/opt/unixnu-linux/CommandLineTools/usr/bin \\
        scripts/build-a14-camera-extension.py OUT

Needs rcodesign and ld64.lld-18 in PATH. OUT gets A14Camera.systemextension, signed ad hoc with entitlements.plist, and prints its
CDHash, which has to be in the trust cache: the system gives the extension's entitlement only to programs it knows.
tools/make-account-addon.py --camera-extension OUT puts it on the drive with its launchd job."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

here = Path(__file__).resolve().parent.parent
source = here / 'package/a14-camera/extension'
out = Path(sys.argv[1]).resolve()
sdk, tools = Path(os.environ['UNIXNU_SDKROOT']), Path(os.environ['XNU_TOOLCHAIN_BIN'])
work = out / 'work'
(work / 'bin').mkdir(parents=True, exist_ok=True)
stubs = work / 'stubs'
linker = work / 'bin/ld'
linker.write_text(f'#!/bin/sh\nexec {tools}/ld "$@" -L{stubs}/lib -F{stubs}/fw\n')
linker.chmod(0o755)
env = dict(os.environ, PATH=f'{work}/bin:{os.environ["PATH"]}')
frameworks = 'Foundation CoreFoundation IOSurface IOKit CoreMediaIO CoreMedia CoreVideo'.split()
if not (stubs / 'fw/CoreMediaIO.framework/CoreMediaIO').is_file():
    # The stand-ins of tools/gpu-addon-linux/stub-dylibs.py, for this program's frameworks.
    script = (here / 'tools/gpu-addon-linux/stub-dylibs.py').read_text()
    start, end = script.index("for f in '"), script.index("make(SDK / 'System/Library/PrivateFrameworks")
    script = script[:start] + f'for f in {frameworks!r}:\n' + script[script.index('\n', start) + 1:end]
    subprocess.run([sys.executable, '-c', script, str(stubs)], check=True, env=env, stderr=subprocess.DEVNULL)
bundle = out / 'A14Camera.systemextension/Contents'
shutil.rmtree(bundle.parent, ignore_errors=True)
(bundle / 'MacOS').mkdir(parents=True)
program = bundle / 'MacOS/A14CameraExtension'
flags = ['-target', 'arm64e-apple-macos27.0', '-isysroot', str(sdk), '-fobjc-arc', '-fblocks', '-Os', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-parameter', '-Wno-unused-command-line-argument']
subprocess.run([tools / 'clang', *flags, '-c', source / 'main.m', '-o', work / 'main.o'], check=True, env=env)
subprocess.run([tools / 'clang', *flags, f'-B{work}/bin', work / 'main.o', '-o', program, '-lobjc',
                *[x for f in frameworks if f != 'IOSurface' for x in ('-framework', f)]], check=True, env=env, stderr=subprocess.DEVNULL)
shutil.copy(source / 'Info.plist', bundle / 'Info.plist')
codesign = here / 'tools/gpu-addon-linux/codesign'
subprocess.run([sys.executable, codesign, '--force', '--sign', '-', '--pagesize', '4096', '--identifier', 'org.unixnu.a14.camera',
                '--entitlements', source / 'entitlements.plist', program], check=True, env=env)
subprocess.run([sys.executable, codesign, '--verify', '--strict', program], check=True, env=env)
shown = subprocess.run([sys.executable, codesign, '--display', '--verbose=4', program], check=True, env=env, capture_output=True, text=True).stderr
print(next(line for line in shown.splitlines() if line.startswith('CDHash=')))
