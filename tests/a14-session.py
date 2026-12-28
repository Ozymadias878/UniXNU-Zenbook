#!/usr/bin/env python3
"""The scripts that the account addon puts into macOS, with stand-ins for macOS's programs: python3 tests/a14-session.py
session.sh runs its checks once for each version, and report.sh finds out where a program crashed. Needs node for the JavaScript."""
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

addon = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'tools/make-account-addon.py'))
session, report = addon['session']('tester').decode(), addon['report']().decode()
for script in (session, report):
    subprocess.run(['sh', '-n'], input=script, text=True, check=True)
    assert '@' not in re.sub(r'\$@', '', script), 'a placeholder is left'

STUB = '''#!/bin/sh
name=$(basename "$0")
echo "$name $*" >> @LOG@
case "$name $1 $2" in
    'uname -v '*) cat @ROOT@/version ;;
    'stat -f %Su') echo tester ;;
    'launchctl print-disabled '*) cat @ROOT@/disabled ;;
    'launchctl disable '*) printf '\\t"%s" => disabled\\n' "${2#system/}" >> @ROOT@/disabled ;;
esac
'''
STAND_INS = ('log sleep stat uname launchctl ioreg diskutil plutil df sudo osascript system_profiler ps killall id gzip base64 defaults').split()


def start(root):
    """One start of macOS: the programs that session.sh ran."""
    log = root / 'log'
    log.write_text('')
    script = session.replace('relay &\n', '').replace('/private/var', f'{root}/var').replace('/Library/GPUBundles', f'{root}/bundles')
    script = re.sub(r'(?<![\w.])/(?:usr/)?s?bin/(%s)\b' % '|'.join(STAND_INS), lambda m: f'{root}/bin/{m[1]}', script)
    (root / 'session.sh').write_text(script)
    said = subprocess.run(['sh', root / 'session.sh'], text=True, capture_output=True, timeout=60)
    assert said.returncode == 0 and not said.stderr, said
    return said.stdout, log.read_text()


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for part in ('bin', 'var/db', 'bundles/A/Contents/MacOS'):
        (root / part).mkdir(parents=True)
    for name in STAND_INS:
        (root / 'bin' / name).write_text(STUB.replace('@LOG@', f'{root}/log').replace('@ROOT@', str(root)))
        (root / 'bin' / name).chmod(0o755)
    (root / 'var/db/.a14-icons-drawn-again').touch()
    (root / 'disabled').write_text('\t"com.apple.other" => enabled\n')
    (root / 'version').write_text('kernel 1\n')
    driver = root / 'bundles/A/Contents/MacOS/A'
    driver.write_text('driver 1')
    checks = lambda log: len(re.findall(r'^sudo .*a14-gpu-check', log, re.M))
    said, log = start(root)
    assert 'checks in this start: 1' in said and checks(log) == 3 and 'log show' in log, log
    assert log.count('launchctl disable system/com.apple.prngseedd') == 1 and 'job com.apple.prngseedd off, status 0' in said, said
    said, log = start(root)
    assert 'checks in this start: 0' in said and not checks(log) and 'log show' not in log and 'system_profiler' not in log, log
    assert 'diskutil' in log or 'ioreg' in log, 'the size of the volume is looked at in every start'
    assert 'launchctl disable' not in log, 'the job is switched off once'
    driver.write_text('driver 2')
    assert checks(start(root)[1]) == 3 and not checks(start(root)[1])
    (root / 'version').write_text('kernel 2\n')
    assert checks(start(root)[1]) == 3 and not checks(start(root)[1])

    # Crash reports as macOS writes them: a line about the report, then the report.
    def crash(name, time, offset, **more):
        body = {'procName': name, 'captureTime': f'2026-12-28 {time}.0000 -0500', 'usedImages': [{'name': 'libA.dylib', 'path': '/Users/tester/secret'}, {}],
                'exception': {'type': 'EXC_BREAKPOINT', 'signal': 'SIGTRAP'}, 'termination': {'namespace': 'SIGNAL', 'indicator': 'Trace/BPT trap: 5'},
                'threads': [{'frames': []}, {'triggered': True, 'queue': 'q', 'frames': [
                    {'imageIndex': 0, 'imageOffset': offset, 'symbol': 'one'}, {'imageIndex': 1, 'imageOffset': 32}]}], **more}
        path = root / f'{name}-{time}.ips'
        path.write_text(json.dumps({'app_name': name}) + '\n' + json.dumps(body, indent=1))
        return str(path)

    files = [crash('Photo Booth', '10:00:00', 16), crash('Photo Booth', '10:05:00', 16),
             crash('other', '11:00:00', 4096, asi={'libdispatch.dylib': ['BUG IN CLIENT'], 'Private': ['not this']}), str(root / 'none.ips')]
    run = addon['STACKS'] + '''
const fs = require('fs');
console.log(report(JSON.parse(process.argv[2]), f => fs.readFileSync(f, 'utf8')));
console.log(report([], null));
'''
    (root / 'run.js').write_text(run)
    out = subprocess.run(['node', root / 'run.js', json.dumps(files)], text=True, capture_output=True, check=True).stdout.splitlines()
    assert out[0].startswith('unread ')
    assert out[1] == 'Photo Booth 2 times, 12-28 10:00:00 to 12-28 10:05:00: EXC_BREAKPOINT | SIGTRAP | SIGNAL | Trace/BPT trap: 5 | q', out[1]
    assert out[2] == '  libA.dylib+10(one) ?+20', out[2]
    assert out[3].startswith('other 1 times, 12-28 11:00:00: ') and out[3].endswith('BUG IN CLIENT') and out[4] == '  libA.dylib+1000(one) ?+20'
    assert out[5:] == ['none'] and 'secret' not in str(out)
print('PASS')
