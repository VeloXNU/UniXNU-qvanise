"""Rebuild the board driver in the pmgr-native-v5 Mac lane's relink workspace."""
import json
from pathlib import Path
import re
import shutil
import subprocess

base = Path('/Volumes/data/nt01-kit/lanes/pmgr-native-v5/mac')
source_tree = Path.home() / 'nt01-unixnu'
stage = source_tree / 'a5-gmu-alloc-observe.oQJfRtbS'
objdir = stage / 'stage/out/qvanise/ipados-27.0.1-24A446/qvanise/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT'
config = source_tree / 'desktop-gpu-merge-dv1js0h6/unified/KernelConfigTables.cpp'
source = Path(__file__).with_name('Nt01PmgrProvider.cpp')
if source.resolve() != (base / source.name).resolve():
    shutil.copyfile(source, base / source.name)

table = config.read_text()
start = '    "("'
if table.count(start) != 1:
    raise ValueError('Unexpected kernel config table layout')
entry = '\n    "{ IOClass = Nt01PmgrProvider; IOProviderClass = IOPlatformDevice; IONameMatch = \'nt01-pmgr\'; },"'
(base / 'KernelConfigTables.cpp').write_text(table.replace(start, start + entry))
for stem in ('Nt01PmgrProvider', 'KernelConfigTables'):
    args = json.loads((stage / 'clock/command.json').read_text())
    for i, arg in enumerate(args):
        arg = re.sub(r'/Users/[^/]+/[^/]+/[^/]+/stage/', str(stage / 'stage') + '/', arg)
        if Path(arg).stem == 'Nt01SdeResourceProbe':
            arg = str(base / (stem + Path(arg).suffix))
        args[i] = arg
    subprocess.run(args, cwd=objdir, check=True)

filelist = base / 'relink/qud.filelist'
rows = filelist.read_text().splitlines()
table_obj = str(base / 'KernelConfigTables.o')
driver_obj = str(base / 'Nt01PmgrProvider.o')
if driver_obj not in rows:
    index, = [i for i, row in enumerate(rows) if Path(row).name == 'KernelConfigTables.cpo']
    rows[index:index + 1] = [table_obj, driver_obj]
    filelist.write_text('\n'.join(rows) + '\n')
elif rows.count(driver_obj) != 1 or rows.count(table_obj) != 1:
    raise ValueError('Duplicate provider or missing config table in file list')
subprocess.run(['python3', 'relink/do_relink.py'], cwd=base, check=True)
