#!/usr/bin/env python3
"""Safely pack and stream-write iPadOS 18.6.2 (22G100) into NT01 /dev/block/sda13 at 16 GiB offset."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import time

ADB = "/Volumes/data/tools/android-sdk/platform-tools/adb"
SERIAL = "YOUR_DEVICE_SERIAL"
MAC = "user@mac-build-host"
PARTITION_BYTES = 274877886464  # /dev/block/sda13
MIB = 1024 * 1024
BASE_OFFSET = 16 * 1024 * MIB  # 0x400000000 (16 GiB), strictly past iPadOS 27 (14.67 GiB)

ROOT = Path(".")
BACKUPS = ROOT / "backups"
VROOT = ROOT / "build/vroot-22G100"

PAYLOADS = [
    ("OS", ROOT / "ipsw/22G100/043-18695-102.dmg", 512, 1),
    ("SystemOS", ROOT / "ipsw/22G100/043-19485-102.dmg", 512, 1),
    ("OS.vroot", VROOT / "build/verified-root-OS/hashes.bin", 4096, 3),
    ("SystemOS.vroot", VROOT / "build/verified-root-SystemOS/hashes.bin", 4096, 3),
]


def ssh_cmd(remote_shell_cmd: str, **kwargs):
    return subprocess.run(["ssh", "-T", MAC, remote_shell_cmd], **kwargs)


def verify_backup():
    hdr_path = BACKUPS / "sda13-ipados27-hdr.bin"
    hdr = hdr_path.read_bytes()
    assert len(hdr) == 4096 and hdr[:8] == b"SHNGROOT", "Missing/invalid iPadOS 27 header backup"
    assert hashlib.sha256(hdr[:4064]).digest() == hdr[4064:4096], "Backup header digest invalid"
    _, _, total27 = struct.unpack_from("<IIQ", hdr, 8)
    assert total27 <= BASE_OFFSET, f"iPadOS 27 total {total27:#x} overlaps BASE_OFFSET {BASE_OFFSET:#x}"
    print(f"[check] Verified iPadOS 27 backup ({total27 / (1024**3):.2f} GiB < 16.00 GiB base)")


def test_device_tools():
    rnd = os.urandom(65536)
    exp = hashlib.sha256(rnd).hexdigest()
    p = ssh_cmd(f'{ADB} -s {SERIAL} shell "su -c sha256sum"', input=rnd, capture_output=True, check=True)
    got = p.stdout.decode().strip().split()[0]
    assert got == exp, f"Binary pipe mismatch: {got} != {exp}"
    p2 = ssh_cmd(
        f'{ADB} -s {SERIAL} shell "su -c \\"dd if=/dev/block/sda13 iflag=skip_bytes,count_bytes skip=4096 count=12345 bs=4194304 2>/dev/null | wc -c\\""',
        capture_output=True, text=True, check=True
    )
    assert int(p2.stdout.strip()) == 12345, f"toybox dd skip_bytes/count_bytes failed: {p2.stdout!r}"
    print("[check] Verified ADB binary transparency and toybox dd skip_bytes/count_bytes")


def sha256_file(path: Path) -> tuple[int, bytes]:
    h = hashlib.sha256()
    sz = 0
    with path.open("rb") as f:
        while chunk := f.read(4 * MIB):
            h.update(chunk)
            sz += len(chunk)
    return sz, h.digest()


def on_device_sha256(offset: int, size: int) -> str:
    cmd = (
        f'{ADB} -s {SERIAL} shell '
        f'"su -c \\"dd if=/dev/block/sda13 iflag=skip_bytes,count_bytes '
        f'skip={offset} count={size} bs=4194304 2>/dev/null | sha256sum\\""'
    )
    p = ssh_cmd(cmd, capture_output=True, text=True, check=True)
    return p.stdout.strip().split()[0]


def stream_write_payload(name: str, path: Path, offset: int, size: int):
    assert offset % MIB == 0
    seek_mib = offset // MIB
    remote = (
        f'{ADB} -s {SERIAL} shell '
        f'"su -c \\"dd of=/dev/block/sda13 bs={MIB} seek={seek_mib} conv=notrunc 2>&1 && sync\\""'
    )
    print(f"[write] {name}: {size} B ({size / MIB:.2f} MiB) -> sda13 @ {offset:#x} (seek={seek_mib} MiB)", flush=True)
    t0 = time.time()
    proc = subprocess.Popen(["ssh", "-T", MAC, remote], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    sent = 0
    last_log = 0.0
    try:
        with path.open("rb") as f:
            while chunk := f.read(4 * MIB):
                proc.stdin.write(chunk)
                sent += len(chunk)
                now = time.time()
                if now - last_log >= 10.0 or sent == size:
                    dt = max(now - t0, 0.001)
                    pct = 100.0 * sent / size
                    print(f"  [{name}] {pct:5.1f}% ({sent / MIB:.1f}/{size / MIB:.1f} MiB) {sent / MIB / dt:.1f} MiB/s", flush=True)
                    last_log = now
        proc.stdin.close()
    except Exception:
        proc.kill()
        raise
    out = proc.stdout.read().decode(errors="replace")
    rc = proc.wait()
    if rc != 0:
        raise RuntimeError(f"Write failed for {name} (rc={rc}):\n{out}")
    print(f"  [{name}] write finished in {time.time() - t0:.1f}s: {out.strip()}", flush=True)


def main():
    verify_backup()
    test_device_tools()

    cursor = BASE_OFFSET
    rows = []
    for name, path, blk, flags in PAYLOADS:
        if not path.is_file():
            raise SystemExit(f"Missing payload: {path}")
        size, digest = sha256_file(path)
        assert cursor % 4096 == 0
        if blk == 512:
            assert size % 512 == 0
        else:
            assert size > 0
        rows.append((name, path, cursor, size, blk, flags, digest))
        cursor += (size + MIB - 1) // MIB * MIB

    total = cursor
    assert total <= PARTITION_BYTES, f"Image total {total} exceeds sda13 capacity {PARTITION_BYTES}"

    header = bytearray(4096)
    header[0:8] = b"SHNGROOT"
    struct.pack_into("<IIQ", header, 8, 2, len(rows), total)
    for idx, (name, _, off, sz, blk, flags, dig) in enumerate(rows):
        struct.pack_into("<32sQQII32s40s", header, 24 + 128 * idx, name.encode(), off, sz, blk, flags, dig, bytes(40))
    header[4064:4096] = hashlib.sha256(bytes(header[:4064])).digest()

    hdr_out = BACKUPS / "sda13-ipados18-hdr.bin"
    hdr_out.write_bytes(header)
    manifest = {
        "base_offset": BASE_OFFSET,
        "total": total,
        "header_sha256": hashlib.sha256(bytes(header)).hexdigest(),
        "entries": [
            {"name": n, "path": str(p), "offset": o, "size": s, "block": b, "flags": f, "sha256": d.hex()}
            for n, p, o, s, b, f, d in rows
        ],
    }
    (BACKUPS / "sda13-ipados18-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print("[manifest] Planned dual-slot SHNGROOT v2 layout (total end =", f"{total / (1024**3):.2f} GiB):")
    for e in manifest["entries"]:
        print(f"  {e['name']:15s} off={e['offset']:#x} size={e['size']} sha256={e['sha256']}")

    # Stream & verify each payload before switching block 0 header!
    for name, path, off, sz, _, _, dig in rows:
        exp_hex = dig.hex()
        cur_hex = on_device_sha256(off, sz)
        if cur_hex == exp_hex:
            print(f"[skip] {name} already verified on sda13 @ {off:#x} ({exp_hex[:16]}...)", flush=True)
            continue
        stream_write_payload(name, path, off, sz)
        got_hex = on_device_sha256(off, sz)
        if got_hex != exp_hex:
            raise SystemExit(f"VERIFY FAILED for {name} @ {off:#x}: expected {exp_hex}, got {got_hex}")
        print(f"[verify OK] {name} @ {off:#x} sha256={got_hex}", flush=True)

    # All 4 payloads verified! Atomically flip the 4 KiB SHNGROOT header at offset 0.
    print("[header] Writing 4096B iPadOS 18 SHNGROOT header to sda13 offset 0...", flush=True)
    ssh_cmd(
        f'{ADB} -s {SERIAL} shell "su -c \\"dd of=/dev/block/sda13 bs=4096 count=1 conv=notrunc 2>&1 && sync\\""',
        input=bytes(header), check=True
    )
    got_hdr = on_device_sha256(0, 4096)
    exp_hdr = hashlib.sha256(bytes(header)).hexdigest()
    assert got_hdr == exp_hdr, f"Header verify failed: {got_hdr} != {exp_hdr}"
    print(f"[header OK] sda13 offset 0 verified sha256={got_hdr}", flush=True)


if __name__ == "__main__":
    main()
