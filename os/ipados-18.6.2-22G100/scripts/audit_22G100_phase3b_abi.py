#!/usr/bin/env python3
"""Audit iPadOS 18.6.2 (22G100) vtable/instance_size/missing/stub ABI vs iPadOS 27 (24A446)."""
import json, pathlib, sys
sys.path.insert(0, "../nt01-unixnu/UniXNU/kits/XnuPrelink")
from kc_image import Image

kc_path = pathlib.Path("./ipsw/22G100/kernelcache.decompressed")
kj = json.loads(pathlib.Path("./hw/phase3b/prelink-check/kernel.json").read_text())
km = json.loads(pathlib.Path("./hw/phase3b/prelink-check/kernel.map.json").read_text())

# Map address -> names from kernel.map.json + original kc
addr_names = {}
for section_key in ("symbols", "named", "matched"):
    if isinstance(km.get(section_key), dict):
        for k, v in km[section_key].items():
            addr_names[k] = v

cache = Image(kc_path.read_bytes())
kern_imgs = {eid: Image(cache.raw, at) for eid, (_, at) in cache.entries.items()}
print("22G100 cache entries:", len(kern_imgs))

# check unstripped symbols in 22G100
for eid in (
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IOSurface",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.iokit.IOGPUFamily",
    "com.apple.iokit.IOCryptoAcceleratorFamily",
    "com.apple.driver.AppleM2ScalerCSCDriver",
):
    im = kern_imgs.get(eid)
    syms = im.symbols() if im else {}
    print(f"  {eid}: syms={len(syms)}")
    for a, ns in list(syms.items())[:5]:
        print(f"    {hex(a)}: {ns}")

print("\n=== Missing targets (from kernel.json) ===")
for kext, mp in sorted(kj.get("missing", {}).items()):
    print(f"  {kext}: {mp}")

# Print kernel.map.json top-level keys and sample
print("\nkernel.map.json keys:", list(km.keys()))
if "functions" in km and isinstance(km["functions"], list):
    by_orig = {f["original"]: f for f in km["functions"] if isinstance(f, dict) and "original" in f}
    for kext in ("com.apple.iokit.IOMobileGraphicsFamily", "com.apple.iokit.IOGPUFamily", "com.apple.iokit.IOSurface", "com.apple.iokit.IOHIDFamily", "com.apple.iokit.IOCryptoAcceleratorFamily"):
        st = kj.get("stubbed", {}).get(kext, {})
        print(f"\n  Stubbed in {kext} ({len(st)}):")
        for addr in st:
            f = by_orig.get(addr, {})
            print(f"    {addr} (x{st[addr]}): name={f.get('name')} kind={f.get('kind')} status={f.get('status')}")
