"""Instrument the lane's XNU service wait, preserving its original matching behavior."""
from pathlib import Path
import json
import subprocess

base = Path('/Volumes/data/nt01-kit/lanes/pmgr-native-v5/mac')
filelist = base / 'relink/qud.filelist'
rows = filelist.read_text().splitlines()
original, = [p for p in rows if Path(p).name == 'IOService.cpo']
spec = json.loads(Path(original + '.json').read_text().strip().rstrip(','))
source = Path(spec['file'])
code = source.read_text()
entry = 'nts_img_wait(matching,false,false);'
exit_point = 'nts_img_wait(matching,true,result!=nullptr);'
assert code.count(entry) == code.count(exit_point) == 1
code = code.replace(entry, entry + '''
    const OSString *requested = OSDynamicCast(OSString, matching->getObject(gIOProviderClassKey));
    const bool logWait = requested && requested->isEqualTo("ApplePMGRNub");
    if (logWait)
        IOLog("Nt01ServiceWait: class=%s timeout=%llu keys=%u\\n",
              requested->getCStringNoCopy(), timeout, matching->getCount());
''')
code = code.replace(exit_point, '''
    if (logWait)
        IOLog("Nt01ServiceWait: returned=%s\\n",
              result ? result->getMetaClass()->getClassName() : "(null)");
    ''' + exit_point)
local = base / 'IOService.cpp'
local.write_text(code)
obj = base / 'IOService-trace.cpo'
args = spec['arguments'][:]
args[args.index(spec['file'])] = str(local)
args[args.index('-o') + 1] = str(obj)
args.extend(['-iquote', str(source.parent)])
subprocess.run(args, cwd=spec['directory'], check=True)
rows[rows.index(original)] = str(obj)
filelist.write_text('\n'.join(rows) + '\n')
