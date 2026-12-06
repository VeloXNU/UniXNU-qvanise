#!/usr/bin/env python3
"""Stage the signed Wi-Fi service on the exact desktop-v8 addon and trust inputs."""
import argparse
import hashlib
from pathlib import Path
import json
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
import zlib


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def modules(path):
    data = path.read_bytes()
    count = struct.unpack_from("<I", data)[0]
    starts = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    return [data[start:end] for start, end in zip(starts, starts[1:])]


def addon_entries(path):
    data = path.read_bytes()
    magic, count, _, size = struct.unpack_from("<8sIIQ", data)
    if magic != b"NGPUADD2" or size != len(data):
        raise ValueError(f"{path}: invalid addon header")
    offset, entries = 24, {}
    for _ in range(count):
        length, mode, size, packed = struct.unpack_from("<IIQQ", data, offset)
        name_offset = offset + 24
        name = data[name_offset:name_offset + length - 1].decode()
        body_offset = name_offset + ((length + 7) & ~7)
        body = zlib.decompress(data[body_offset:body_offset + packed])
        if name in entries or len(body) != size:
            raise ValueError(f"{path}: invalid entry {name}")
        entries[name] = (mode, hashlib.sha256(body).digest())
        offset = body_offset + ((packed + 7) & ~7)
    if offset != len(data):
        raise ValueError(f"{path}: invalid addon length")
    return entries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--service", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--trust", type=Path, required=True)
    args = parser.parse_args()
    scripts = args.core.resolve() / "scripts"
    runtime = args.runtime.resolve()
    service = args.service.resolve()
    out = args.out.resolve()
    addon = runtime / "gpuaddon.bin"
    trust = args.trust.resolve()
    if sha(addon) != "669ff5b4338e94581647b1a25f65e3296b310fcba6e076d87a22cca17f065012":
        raise SystemExit("the input addon does not match desktop-common v8")
    if sha(trust) != "5c7ed6844b51e4dfd808cc5087fd70e35da95c0f11ee1e2181dcaa2e7bb65bff":
        raise SystemExit("the input trust bundle does not match desktop-common v8")
    support = runpy.run_path(str(scripts / "build-boot-runtime.py"))
    os_image = json.loads((runtime / "request.json").read_text())["os_image"]
    out.mkdir(parents=True, exist_ok=False)
    signed_daemon = service / "bin/unixnu-wpa_supplicant"
    supplicant_cdhash = support["verified_cdhash"](signed_daemon)
    if supplicant_cdhash != "243ccd520968bb6957a27b116dcff457406133fb":
        raise SystemExit("supplicant signature does not match the v8 trust cache")
    compat = {}
    with tempfile.TemporaryDirectory(dir=out) as directory:
        work = Path(directory)
        with support["os_mount"](os_image, work) as mounted_os:
            source = mounted_os / "System/Library/xpc/launchd.plist"
            if sha(source) != "7291b582e38f721c69474e266ee669a7f83cf62fe085b08c76dcc6f5e66a6016":
                raise SystemExit("unexpected iPadOS 24A446 launchd cache")
            jobs = plistlib.loads(source.read_bytes())["LaunchDaemons"]
            wifid, = [job for job in jobs.values() if job.get("Label") == "com.apple.wifid"]
            compat["wifid_device_tree_gate"] = wifid.get("_LimitLoadToDeviceTree", [])
            jobs_dir = work / "daemons"
            jobs_dir.mkdir()
            job_name = "org.unixnu.wifi.supplicant.plist"
            job = plistlib.loads((service / "daemons" / job_name).read_bytes())
            old_arg = "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf"
            new_arg = "-c/private/var/ngpu/nt01-wifi/etc/wpa_supplicant.conf"
            arguments = job["ProgramArguments"]
            if arguments.count(old_arg) != 1:
                raise SystemExit("unexpected supplicant configuration path")
            arguments[arguments.index(old_arg)] = new_arg
            (jobs_dir / job_name).write_bytes(plistlib.dumps(job))
            merge = support["merge_launchd_cache"](source, jobs_dir, work / "xpc/launchd.plist")
        merge.update(support["sign_launchd_cache"](work / "xpc/launchd.plist"))
        if not merge["original_entries_preserved"]:
            raise SystemExit("the original iPadOS launchd jobs changed")
        addon_out = out / "kernel.macho.gpuaddon"
        subprocess.run([sys.executable, scripts / "addon-add-dir.py", addon, addon_out,
                        "nt01-wifi/bin", service / "bin", "nt01-wifi/etc", service / "etc/wifi",
                        "nt01-wifi/xpc", work / "xpc"], check=True)

    original = addon_entries(addon)
    updated = addon_entries(addon_out)
    if any(updated.get(name) != data for name, data in original.items()):
        raise SystemExit("an original addon entry changed")
    trust_out = out / "kernel.macho.trustcache"
    subprocess.run([sys.executable, scripts / "trust-append-module.py", trust, trust_out,
                    merge["cdhash"]], check=True)
    if modules(trust_out)[:-1] != modules(trust):
        raise SystemExit("an original trust module changed")
    report = dict(merge, **compat, supplicant_cdhash=supplicant_cdhash,
                  added_addon_entries=sorted(updated.keys() - original.keys()),
                  addon_sha256=sha(addon_out), trust_sha256=sha(trust_out))
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
