#!/usr/bin/env python3
"""Pack iOS 18 Metal2Adreno.bundle into gpuaddon-22G100.bin (NGPUADD2) and append CDHash to trustcache."""
from __future__ import annotations

import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import zlib

ROOT = pathlib.Path(".")
BUNDLE_DIR = ROOT / "hw/phase3b/Metal2Adreno.bundle"
BASE_TRUST = ROOT / "ipsw/22G100/trustcache.bundle"
OUT_ADDON = ROOT / "hw/phase3b/gpuaddon-22G100.bin"
OUT_TRUST = ROOT / "hw/phase3b/trustcache-22G100-m2a.bundle"
APPEND_PY = pathlib.Path("../nt01-unixnu/UniXNU/scripts/trust-append-module.py")

def extract_cdhash(macho_path: pathlib.Path) -> str:
    """Return lowercase 40-char CodeDirectory SHA-256 CDHash from a signed Mach-O."""
    b = macho_path.read_bytes()
    ncmds, _ = struct.unpack_from("<II", b, 16)
    pos = 32
    sig_off = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", b, pos)
        if cmd == 0x1d:
            sig_off, _ = struct.unpack_from("<II", b, pos + 8)
            break
        pos += cmdsize
    if not sig_off:
        raise RuntimeError(f"missing LC_CODE_SIGNATURE in {macho_path}")
    magic, _, count = struct.unpack_from(">III", b, sig_off)
    if magic != 0xfade0cc0:
        raise RuntimeError(f"bad SuperBlob magic 0x{magic:x} in {macho_path}")
    for i in range(count):
        _, off = struct.unpack_from(">II", b, sig_off + 12 + i * 8)
        smagic, slen = struct.unpack_from(">II", b, sig_off + off)
        if smagic == 0xfade0c02:
            cd = b[sig_off + off : sig_off + off + slen]
            return hashlib.sha256(cd).hexdigest()[:40]
    raise RuntimeError(f"missing CodeDirectory in {macho_path}")


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def pack_addon(bundle_dir: pathlib.Path, out_path: pathlib.Path) -> None:
    entries = []
    for p in sorted(bundle_dir.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(bundle_dir).as_posix()
        name = "addons/Metal2Adreno.bundle/" + rel
        mode = 0o755 if p.name == "Metal2Adreno" else 0o644
        entries.append((name, mode, p.read_bytes()))

    body = bytearray()
    for name, mode, data in entries:
        enc = name.encode("utf-8") + b"\x00"
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed))
        body += pad8(enc)
        body += pad8(packed)

    blob = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    out_path.write_bytes(blob)

    # Roundtrip verify
    magic, cnt, _, total = struct.unpack_from("<8sIIQ", blob, 0)
    assert magic == b"NGPUADD2" and total == len(blob) and cnt == len(entries)
    at = 24
    for name, mode, data in entries:
        plen, rmode, rsz, csz = struct.unpack_from("<IIQQ", blob, at)
        at += 24
        rname = blob[at : at + plen - 1].decode("utf-8")
        at += (plen + 7) & ~7
        raw = zlib.decompress(blob[at : at + csz])
        at += (csz + 7) & ~7
        assert rname == name and rmode == mode and rsz == len(data) and raw == data
    assert at == len(blob)
    print(f"gpuaddon-22G100.bin OK: {len(blob)} bytes, entries={cnt}, sha256={hashlib.sha256(blob).hexdigest()}")


def verify_trust(path: pathlib.Path, expected_cdhash: str) -> None:
    data = path.read_bytes()
    cnt = struct.unpack_from("<I", data, 0)[0]
    offs = list(struct.unpack_from(f"<{cnt}I", data, 4)) + [len(data)]
    hashes = set()
    for a, b in zip(offs, offs[1:]):
        mod = data[a:b]
        ver, _, nent = struct.unpack_from("<I16sI", mod, 0)
        stride = {0: 20, 1: 22, 2: 24}[ver]
        assert len(mod) == 24 + nent * stride
        for i in range(nent):
            hashes.add(mod[24 + i * stride : 44 + i * stride].hex())
    assert expected_cdhash in hashes
    print(f"trustcache-22G100-m2a.bundle OK: {len(data)} bytes, modules={cnt}, total_hashes={len(hashes)}, sha256={hashlib.sha256(data).hexdigest()}")


def main() -> None:
    cdhash = extract_cdhash(BUNDLE_DIR / "Metal2Adreno")
    print(f"Metal2Adreno CDHash: {cdhash}")
    pack_addon(BUNDLE_DIR, OUT_ADDON)
    subprocess.run(["python3", str(APPEND_PY), str(BASE_TRUST), str(OUT_TRUST), cdhash], check=True)
    verify_trust(OUT_TRUST, cdhash)


if __name__ == "__main__":
    main()
