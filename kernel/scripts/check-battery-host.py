#!/usr/bin/env python3
"""Host tests of the battery manager codec, refresh cycle and power source mapping (package/tests/battmgr_host.c). Model tests only."""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = ROOT / 'kits/sheng' if (ROOT / 'kits/sheng').is_dir() else ROOT / 'package'

outs = []
with tempfile.TemporaryDirectory() as tmp:
    for name, extra in [('default', []), ('nt01', ['-DNT01_BATTMGR'])]:
        exe = Path(tmp) / f'battmgr-host-{name}'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
                        *extra, str(PACKAGE / 'tests/battmgr_host.c'), str(PACKAGE / 'ShengBattmgr.c'), '-o', str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.strip()
        if not out.startswith('PASS'):
            print(out)
            sys.exit(1)
        outs.append(f'{name}: {out}')
print(' | '.join(outs))
sys.exit(0)
