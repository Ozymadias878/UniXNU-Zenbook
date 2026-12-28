"""Make link-time stub dylibs from an SDK's .tbd files, for an ld64 built without libtapi."""
import os, subprocess, sys, yaml
from pathlib import Path
SDK, OUT = Path(os.environ['UNIXNU_SDKROOT']), Path(sys.argv[1])
CC = os.environ['XNU_TOOLCHAIN_BIN'] + '/clang'
class L(yaml.CSafeLoader): pass
L.add_multi_constructor('', lambda l, s, n: l.construct_mapping(n, True) if isinstance(n, yaml.MappingNode) else l.construct_scalar(n))
def load(p):
    names, weak, docs = set(), set(), list(yaml.load_all(p.read_text(), Loader=L))
    for d in docs:
        for key in ('exports', 'reexports'):
            for e in d.get(key) or []:
                if 'arm64e-macos' not in e['targets']: continue
                names.update(map(str, e.get('symbols') or []))
                weak.update(map(str, e.get('weak-symbols') or []))
                for c in e.get('objc-classes') or []: names.update((f'_OBJC_CLASS_$_{c}', f'_OBJC_METACLASS_$_{c}'))
                for c in e.get('objc-eh-types') or []: names.add(f'_OBJC_EHTYPE_$_{c}')
                names.update(f'_OBJC_IVAR_$_{c}' for c in e.get('objc-ivars') or [])
    return docs[0]['install-name'], names, weak - names
def make(tbd, dst):
    install, names, weak = load(tbd)
    dst.parent.mkdir(parents=True, exist_ok=True)
    s = dst.with_name(dst.name + '.s')
    ok = lambda n: not n.startswith('$ld$')
    s.write_text('.data\n.p2align 3\n' + ''.join(f'.globl "{n}"\n"{n}":\n .quad 0\n' for n in sorted(filter(ok, names))) +
                 ''.join(f'.globl "{n}"\n.weak_definition "{n}"\n"{n}":\n .quad 0\n' for n in sorted(filter(ok, weak))))
    subprocess.run([CC, '-c', s, '-o', str(s) + '.o'], check=True)
    cmd = ['-dylib', '-platform_version', 'macos', '27.0', '27.0', '-install_name', install, '-o', dst, str(s) + '.o']
    if 'libSystem' in install:
        # ld64 won't link anything without libSystem, so LLD makes that stub: as arm64, relabelled arm64e.
        subprocess.run([CC, '-target', 'arm64-apple-macos27.0', '-c', s, '-o', str(s) + '.o'], check=True)
        subprocess.run(['ld64.lld-18', '-arch', 'arm64', *cmd], check=True)
        with open(dst, 'r+b') as f: f.seek(8); f.write(bytes((2, 0, 0, 0x80)))
    else:
        subprocess.run(['ld', '-arch', 'arm64e', *cmd, '-lSystem'], check=True)
    print(install, len(names), len(weak))
for t, d in (('libSystem.B', 'libSystem'), ('libc++.1', 'libc++'), ('libc++abi', 'libc++abi'), ('libobjc.A', 'libobjc'), ('libz.1', 'libz')):
    p = SDK / 'usr/lib' / (t + '.tbd')
    make(p, OUT / 'lib' / (d + '.dylib'))
for f in 'Foundation CoreFoundation Metal IOSurface IOKit OSLog QuartzCore CoreGraphics CoreImage CoreVideo'.split():
    make(SDK / f'System/Library/Frameworks/{f}.framework/{f}.tbd', OUT / f'fw/{f}.framework/{f}')
make(SDK / 'System/Library/PrivateFrameworks/IOGPU.framework/IOGPU.tbd', OUT / 'fw/IOGPU.framework/IOGPU')
# OpenGL's functions (tools/gpu-check) are in a library that its framework only passes on.
gl = SDK / 'System/Library/Frameworks/OpenGL.framework/Versions/A'
make(gl / 'OpenGL.tbd', OUT / 'fw/OpenGL.framework/OpenGL')
make(gl / 'Libraries/libGL.tbd', OUT / 'lib/libGL.dylib')
