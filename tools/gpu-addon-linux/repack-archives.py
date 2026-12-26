"""Rebuild Mesa's static archives with cctools libtool: `ar` on Linux leaves out what ld64 needs."""
from pathlib import Path
import subprocess
import sys

build = Path(sys.argv[1])
for name in sys.argv[2:]:
    query = subprocess.check_output(['ninja', '-C', build, '-t', 'query', name], text=True).splitlines()
    start = next(i for i, line in enumerate(query) if line.strip().startswith('input:'))
    inputs = []
    for line in query[start + 1:]:
        if line.strip().startswith('outputs:'):
            break
        path = line.strip()
        if not path.startswith('|') and path.endswith('.o'):
            inputs.append(path)
    if not inputs:
        sys.exit(f'{name}: no objects found')
    (build / name).unlink()
    subprocess.run(['libtool', '-static', '-no_warning_for_no_symbols', '-o', name, *inputs], cwd=build, check=True)
    print(f'{name}: {len(inputs)} objects', flush=True)
