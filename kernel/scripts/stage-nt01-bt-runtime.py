#!/usr/bin/env python3
"""Run QcaBluetooth host tests and stage signed BT userspace, FW, launchd cache, and trustcache on Mac."""
import argparse
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib


EXPECTED_BLUETOOTHD_SHA256 = "cfd94854d0a2efd3ca4a2de6e55349f43fd0d274a4b8bfa9937f29d9f7208cb1"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def read_addon(path: Path) -> dict[str, tuple[int, bytes]]:
    data = path.read_bytes()
    magic, count, _, total_size = struct.unpack_from("<8sIIQ", data, 0)
    if magic != b"NGPUADD2" or total_size != len(data):
        raise SystemExit(f"invalid addon header in {path}")
    at = 24
    out: dict[str, tuple[int, bytes]] = {}
    for _ in range(count):
        plen, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        name = data[at:at + plen - 1].decode()
        at += (plen + 7) & ~7
        body = zlib.decompress(data[at:at + packed])
        if len(body) != size:
            raise SystemExit(f"size mismatch in addon entry {name}")
        at += (packed + 7) & ~7
        out[name] = (mode, body)
    if at != len(data):
        raise SystemExit(f"trailing bytes in addon {path}")
    return out


def read_trust_modules(path: Path) -> tuple[list[bytes], set[str]]:
    data = path.read_bytes()
    count = struct.unpack_from("<I", data, 0)[0]
    offsets = list(struct.unpack_from(f"<{count}I", data, 4)) + [len(data)]
    modules: list[bytes] = []
    hashes: set[str] = set()
    for a, b in zip(offsets, offsets[1:]):
        mod = data[a:b]
        version, _, nentries = struct.unpack_from("<I16sI", mod, 0)
        stride = {0: 20, 1: 22, 2: 24}[version]
        if len(mod) != 24 + nentries * stride:
            raise SystemExit("corrupt trustcache module length")
        modules.append(mod)
        for i in range(nentries):
            hashes.add(mod[24 + i * stride:44 + i * stride].hex())
    return modules, hashes


def verify_xpc_plist(data: bytes) -> None:
    xpc = ctypes.CDLL("/usr/lib/system/libxpc.dylib")
    xpc.xpc_create_from_plist.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    xpc.xpc_create_from_plist.restype = ctypes.c_void_p
    xpc.xpc_dictionary_get_value.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    xpc.xpc_dictionary_get_value.restype = ctypes.c_void_p
    xpc.xpc_dictionary_get_string.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    xpc.xpc_dictionary_get_string.restype = ctypes.c_char_p
    xpc.xpc_release.argtypes = [ctypes.c_void_p]

    buf = ctypes.create_string_buffer(data)
    parsed = xpc.xpc_create_from_plist(buf, len(data))
    if not parsed:
        raise SystemExit("libxpc failed to parse launchd.plist")
    try:
        jobs = xpc.xpc_dictionary_get_value(parsed, b"LaunchDaemons")
        if not jobs:
            raise SystemExit("LaunchDaemons missing in launchd.plist")
        bluetool = xpc.xpc_dictionary_get_value(jobs, b"/System/Library/LaunchDaemons/com.apple.BlueTool.plist")
        if not bluetool or xpc.xpc_dictionary_get_string(bluetool, b"UserName") != b"root":
            raise SystemExit("com.apple.BlueTool UserName != root in XPC plist")
        wifi = xpc.xpc_dictionary_get_value(jobs, b"/System/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist")
        if not wifi:
            raise SystemExit("org.unixnu.wifi.supplicant missing in XPC plist")
    finally:
        xpc.xpc_release(parsed)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", required=True, type=Path)
    ap.add_argument("--inputs", required=True, type=Path)
    ap.add_argument("--addon-in", required=True, type=Path)
    ap.add_argument("--trust-in", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--os-dmg", required=True, type=Path)
    ap.add_argument("--fw-src", required=True, type=Path)
    args = ap.parse_args()

    repo = args.repo.resolve()
    ksrc = repo / "src" / "kernel"
    qca = ksrc / "drivers" / "QcaBluetooth"
    scripts = args.inputs.resolve() / "smp8-telemetry-kimi/stage/core/scripts"
    out = args.out.resolve()
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True, exist_ok=True)

    spec = importlib.util.spec_from_file_location("build_boot_runtime", scripts / "build-boot-runtime.py")
    assert spec and spec.loader
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)

    with tempfile.TemporaryDirectory(prefix="bt-os-mnt-", dir="/tmp") as td:
        work = Path(td)
        mnt = work / "os-mount"
        mnt.mkdir()
        subprocess.run(
            ["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mnt), str(args.os_dmg)],
            check=True,
        )
        try:
            bluetoothd = mnt / "usr/sbin/bluetoothd"
            bt_sha = sha256_file(bluetoothd)
            if bt_sha != EXPECTED_BLUETOOTHD_SHA256:
                raise SystemExit(f"unexpected bluetoothd sha256: {bt_sha}")

            # 1. Host unit tests for QcaBluetooth
            subprocess.run([sys.executable, str(qca / "tools/test-geni.py")], check=True)
            subprocess.run([sys.executable, str(qca / "tools/test-runtime.py")], check=True)
            subprocess.run([sys.executable, str(qca / "tools/test-type0.py"), str(bluetoothd)], check=True)

            # 2. Build signed userspace + stage firmware
            stage = out / "stage"
            subprocess.run(
                [
                    sys.executable,
                    str(ksrc / "scripts/build-bluetooth-userspace.py"),
                    str(stage),
                    "ios27",
                    "--os-root",
                    str(mnt),
                    "--component",
                    str(qca),
                    "--firmware-source",
                    str(args.fw_src),
                ],
                check=True,
            )
        finally:
            subprocess.run(["hdiutil", "detach", "-force", str(mnt)], check=False)

        report = json.loads((stage / "report.json").read_text())
        for rel in ("bin/bluetoothd", "bin/BlueTool", "lib/QcaBTType0.dylib"):
            (stage / "userland" / rel).chmod(0o755)
        (stage / "userland/bin/QcaBluetooth.runtime").chmod(0o644)
        for fw_file in (stage / "firmware/qca").iterdir():
            fw_file.chmod(0o644)

        # 3. Rebuild and sign nt01-wifi/xpc/launchd.plist preserving all stock + wifi jobs + BlueTool overrides
        before_entries = read_addon(args.addon_in)
        if "nt01-wifi/xpc/launchd.plist" not in before_entries:
            raise SystemExit("addon-in missing nt01-wifi/xpc/launchd.plist")
        orig_plist = work / "launchd.orig.plist"
        orig_plist.write_bytes(before_entries["nt01-wifi/xpc/launchd.plist"][1])
        empty_daemons = work / "empty-daemons"
        empty_daemons.mkdir()
        xpc_dir = stage / "nt01-wifi-xpc"
        plist_out = xpc_dir / "launchd.plist"
        merge_info = builder.merge_launchd_cache(
            orig_plist,
            empty_daemons,
            plist_out,
            job_overrides=report["launchd_job_overrides"],
        )
        verify_xpc_plist(plist_out.read_bytes())
        sig_info = builder.sign_launchd_cache(plist_out)
        plist_sig = xpc_dir / "launchd.plist.sig"
        plist_out.chmod(0o644)
        plist_sig.chmod(0o644)
        launchd_cdhash = builder.verified_cdhash(plist_out, plist_sig)

        # 4. Pack updated gpuaddon preserving every unrelated original entry
        addon_out = out / "kernel.macho.gpuaddon"
        subprocess.run(
            [
                sys.executable,
                str(scripts / "addon-add-dir.py"),
                str(args.addon_in),
                str(addon_out),
                "bluetooth-bin",
                str(stage / "userland/bin"),
                "bluetooth-lib",
                str(stage / "userland/lib"),
                "firmware/qca",
                str(stage / "firmware/qca"),
                "nt01-wifi/xpc",
                str(xpc_dir),
            ],
            check=True,
        )
        after_entries = read_addon(addon_out)
        allowed_prefixes = ("bluetooth-bin/", "bluetooth-lib/", "firmware/qca/", "nt01-wifi/xpc/")
        for name, (mode, body) in before_entries.items():
            if not name.startswith(allowed_prefixes):
                if after_entries.get(name) != (mode, body):
                    raise SystemExit(f"unrelated addon entry modified: {name}")
        for name in ("bluetooth-bin/bluetoothd", "bluetooth-bin/BlueTool", "bluetooth-lib/QcaBTType0.dylib"):
            if (after_entries[name][0] & 0o777) != 0o755:
                raise SystemExit(f"expected 0755 mode for {name}")
        for name in ("bluetooth-bin/QcaBluetooth.runtime", "firmware/qca/hmtbtfw20.tlv", "firmware/qca/hmtnv20.bin",
                     "nt01-wifi/xpc/launchd.plist", "nt01-wifi/xpc/launchd.plist.sig"):
            if (after_entries[name][0] & 0o777) != 0o644:
                raise SystemExit(f"expected 0644 mode for {name}, got {oct(after_entries[name][0])}")

        # 5. Append 4 new CDHashes into kernel.macho.trustcache
        new_cdhashes = sorted({
            report["files"]["bin/bluetoothd"]["cdhash"],
            report["files"]["bin/BlueTool"]["cdhash"],
            report["files"]["lib/QcaBTType0.dylib"]["cdhash"],
            launchd_cdhash,
        })
        trust_out = out / "kernel.macho.trustcache"
        subprocess.run(
            [sys.executable, str(scripts / "trust-append-module.py"), str(args.trust_in), str(trust_out), *new_cdhashes],
            check=True,
        )
        old_mods, _ = read_trust_modules(args.trust_in)
        new_mods, all_trusted = read_trust_modules(trust_out)
        if new_mods[:len(old_mods)] != old_mods:
            raise SystemExit("original trustcache modules changed")
        if not set(new_cdhashes) <= all_trusted:
            raise SystemExit("missing newly appended CDHashes in trustcache")

        summary = {
            "addon_sha256": sha256_file(addon_out),
            "addon_bytes": addon_out.stat().st_size,
            "addon_entries": len(after_entries),
            "trust_sha256": sha256_file(trust_out),
            "trust_bytes": trust_out.stat().st_size,
            "trust_modules": len(new_mods),
            "new_cdhashes": new_cdhashes,
            "launchd_merge": merge_info,
            "launchd_sig": sig_info,
            "files": report["files"],
            "firmware": report["firmware"],
        }
        (out / "bt-stage-report.json").write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
