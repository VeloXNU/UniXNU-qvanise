#!/usr/bin/env python3
"""Stage NT01 Wi-Fi userspace (supplicant + launchd cache + optional diag daemon) onto baseline gpuaddon + trustcache."""
import argparse
import hashlib
import json
import plistlib
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def modules(path: Path) -> list[bytes]:
    data = path.read_bytes()
    count = struct.unpack_from("<I", data)[0]
    starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    return [data[start:end] for start, end in zip(starts, starts[1:])]


def addon_entries(path: Path) -> dict[str, tuple[int, bytes]]:
    data = path.read_bytes()
    magic, count, _, size = struct.unpack_from("<8sIIQ", data)
    if magic != b"NGPUADD2" or size != len(data):
        raise ValueError(f"{path}: invalid addon header")
    offset, entries = 24, {}
    for _ in range(count):
        length, mode, sz, packed = struct.unpack_from("<IIQQ", data, offset)
        name_offset = offset + 24
        name = data[name_offset:name_offset + length - 1].decode()
        body_offset = name_offset + ((length + 7) & ~7)
        body = zlib.decompress(data[body_offset:body_offset + packed])
        if name in entries or len(body) != sz:
            raise ValueError(f"{path}: invalid entry {name}")
        entries[name] = (mode, hashlib.sha256(body).digest())
        offset = body_offset + ((packed + 7) & ~7)
    if offset != len(data):
        raise ValueError(f"{path}: invalid addon length")
    return entries


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--os-image", type=Path, required=True)
    parser.add_argument("--addon", type=Path, required=True)
    parser.add_argument("--trust", type=Path, required=True)
    parser.add_argument("--service", type=Path, required=True)
    parser.add_argument("--extra-bin-dir", type=Path, help="Optional extra bin directory merged into nt01-wifi/bin")
    parser.add_argument("--extra-daemons-dir", type=Path, help="Optional extra LaunchDaemons directory merged into xpc cache")
    parser.add_argument("--extra-cdhash", action="append", default=[], help="Extra binary cdhash hex to append to trustcache")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    scripts = args.core.resolve() / "scripts"
    addon = args.addon.resolve()
    trust = args.trust.resolve()
    service = args.service.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    support = runpy.run_path(str(scripts / "build-boot-runtime.py"))
    signed_daemon = service / "bin/unixnu-wpa_supplicant"
    supplicant_cdhash = support["verified_cdhash"](signed_daemon)
    if supplicant_cdhash != "243ccd520968bb6957a27b116dcff457406133fb":
        raise SystemExit("supplicant signature does not match expected cdhash")

    with tempfile.TemporaryDirectory(dir=out) as directory:
        work = Path(directory)
        bin_stage = work / "bin"
        shutil.copytree(service / "bin", bin_stage)
        if args.extra_bin_dir:
            for item in sorted(args.extra_bin_dir.iterdir()):
                if item.is_file():
                    shutil.copy2(item, bin_stage / item.name)

        with support["os_mount"](str(args.os_image.resolve()), work) as mounted_os:
            source = mounted_os / "System/Library/xpc/launchd.plist"
            if sha(source) != "7291b582e38f721c69474e266ee669a7f83cf62fe085b08c76dcc6f5e66a6016":
                raise SystemExit("unexpected iPadOS 24A446 launchd cache")
            jobs_dir = work / "daemons"
            jobs_dir.mkdir()
            job_name = "org.unixnu.wifi.supplicant.plist"
            job = plistlib.loads((service / "daemons" / job_name).read_bytes())
            old_arg = "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf"
            new_arg = "-c/private/var/ngpu/nt01-wifi/etc/wpa_supplicant.conf"
            arguments = job["ProgramArguments"]
            if old_arg in arguments:
                arguments[arguments.index(old_arg)] = new_arg
            (jobs_dir / job_name).write_bytes(plistlib.dumps(job))
            if args.extra_daemons_dir:
                for p in sorted(args.extra_daemons_dir.glob("*.plist")):
                    shutil.copy2(p, jobs_dir / p.name)
            merge = support["merge_launchd_cache"](source, jobs_dir, work / "xpc/launchd.plist")
        merge.update(support["sign_launchd_cache"](work / "xpc/launchd.plist"))
        if not merge["original_entries_preserved"]:
            raise SystemExit("the original iPadOS launchd jobs changed")
        addon_out = out / "kernel.macho.gpuaddon"
        if addon_out.exists():
            addon_out.unlink()
        subprocess.run([sys.executable, str(scripts / "addon-add-dir.py"), str(addon), str(addon_out),
                        "nt01-wifi/bin", str(bin_stage), "nt01-wifi/etc", str(service / "etc/wifi"),
                        "nt01-wifi/xpc", str(work / "xpc")], check=True)

    original = addon_entries(addon)
    updated = addon_entries(addon_out)
    if any(updated.get(name) != data for name, data in original.items()):
        raise SystemExit("an original addon entry changed")

    trust_cur = trust
    trust_out = out / "kernel.macho.trustcache"
    cdhashes = [merge["cdhash"]] + list(args.extra_cdhash)
    # Append supplicant_cdhash only if not already present in base trustcache
    if bytes.fromhex(supplicant_cdhash) not in trust.read_bytes():
        cdhashes.insert(0, supplicant_cdhash)
    for idx, ch in enumerate(cdhashes):
        step_out = trust_out if idx == len(cdhashes) - 1 else out / f"trust.step{idx}"
        if step_out.exists():
            step_out.unlink()
        subprocess.run([sys.executable, str(scripts / "trust-append-module.py"), str(trust_cur), str(step_out), ch], check=True)
        if trust_cur != trust and trust_cur.exists():
            trust_cur.unlink()
        trust_cur = step_out

    report = dict(merge, supplicant_cdhash=supplicant_cdhash,
                  extra_cdhashes=args.extra_cdhash,
                  added_addon_entries=sorted(updated.keys() - original.keys()),
                  addon_sha256=sha(addon_out), trust_sha256=sha(trust_out))
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("addon_sha256:", report["addon_sha256"])
    print("trust_sha256:", report["trust_sha256"])


if __name__ == "__main__":
    main()
