#!/usr/bin/env python3
"""Fetch and decrypt OS and Cryptex1,SystemOS DMGs from the 22G100 IPSW using HTTP Range requests."""
import hashlib
import json
import subprocess
import sys
import time
import zipfile
from pathlib import Path

sys.path.insert(0, "../nt01-unixnu/UniXNU/scripts")
from unixnu.ipsw import RangeFile

URL = "https://updates.cdn-apple.com/2025SummerFCS/fullrestores/093-20862/BF8D92CD-F191-40D3-B49E-7D875A47CE30/iPad_Pro_M4_18.6.2_22G100_Restore.ipsw"
OUT = Path("./ipsw/22G100")
MANIFEST = json.loads((OUT / "manifest_summary.json").read_text())["dmg_metadata"]
IPSW_BIN = "/home/developer/.local/bin/ipsw"
CHUNK = 8 << 20


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while buf := f.read(CHUNK):
            h.update(buf)
    return h.hexdigest()


def extract_member(zf: zipfile.ZipFile, stream: RangeFile, component: str, member: str):
    expected_size = MANIFEST[component]["zip_size"]
    aea = OUT / member
    meta = aea.with_suffix(aea.suffix + ".json")
    if aea.is_file() and meta.is_file() and aea.stat().st_size == expected_size:
        print(f"[skip extract] {member} already present ({expected_size} bytes)", flush=True)
        return aea

    partial = aea.with_suffix(aea.suffix + ".partial")
    info = zf.getinfo(member)
    assert info.file_size == expected_size, f"{member}: {info.file_size} != {expected_size}"
    if info.compress_type != zipfile.ZIP_STORED or info.compress_size != expected_size:
        raise SystemExit(f"{member} is not ZIP_STORED; cannot raw-resume")

    with zf.open(member):
        data_start = stream.tell()

    existing = partial.stat().st_size if partial.is_file() else 0
    if existing > expected_size:
        print(f"[reset partial] {member} partial ({existing}) > expected ({expected_size})", flush=True)
        existing = 0
    elif existing >= 16:
        stream.seek(data_start)
        remote_head = stream.read(16)
        with partial.open("rb") as pf:
            local_head = pf.read(16)
        if remote_head != local_head:
            print(f"[reset partial] {member} header mismatch; restarting", flush=True)
            existing = 0

    mode = "ab" if existing > 0 else "wb"
    if existing > 0:
        print(
            f"[resume] {component}: {member} from {existing / (1 << 20):.1f}/{expected_size / (1 << 20):.1f} MiB",
            flush=True,
        )
    else:
        print(f"[extract] {component}: {member} ({expected_size / (1 << 30):.2f} GiB)", flush=True)

    started = reported = time.monotonic()
    done = existing
    stream.seek(data_start + existing)
    remaining = expected_size - existing
    if remaining > 0:
        with partial.open(mode) as dst:
            with stream.prefetch(data_start + existing, remaining, workers=16):
                while done < expected_size:
                    to_read = min(CHUNK, expected_size - done)
                    buf = stream.read(to_read)
                    if not buf:
                        raise SystemExit(f"Unexpected EOF fetching {member} at {done}")
                    dst.write(buf)
                    done += len(buf)
                    now = time.monotonic()
                    if now - reported >= 15 or done == expected_size:
                        elapsed = max(now - started, 0.001)
                        speed = (done - existing) / elapsed
                        eta = int((expected_size - done) / speed) if speed else 0
                        print(
                            f"  [{member}] {100 * done / expected_size:.1f}% "
                            f"({done / (1 << 20):.1f}/{expected_size / (1 << 20):.1f} MiB) "
                            f"{speed / (1 << 20):.1f} MiB/s ETA {eta}s",
                            flush=True,
                        )
                        reported = now

    if partial.stat().st_size != expected_size:
        raise SystemExit(f"Size mismatch for {member}: {partial.stat().st_size} != {expected_size}")
    print(f"[hash] computing sha256/sha384 for {member}...", flush=True)
    h256 = hashlib.sha256()
    h384 = hashlib.sha384()
    with partial.open("rb") as pf:
        while buf := pf.read(CHUNK):
            h256.update(buf)
            h384.update(buf)
    partial.replace(aea)
    meta.write_text(
        json.dumps(
            {
                "component": component,
                "member": member,
                "size": expected_size,
                "sha256": h256.hexdigest(),
                "sha384": h384.hexdigest(),
            },
            indent=2,
        )
        + "\n"
    )
    print(f"[extracted] {member} sha256={h256.hexdigest()}", flush=True)
    return aea


def decrypt_aea(aea: Path):
    dmg = aea.with_suffix("")  # strips .aea -> .dmg
    dmg_meta = dmg.with_suffix(dmg.suffix + ".json")
    aea_meta = json.loads(aea.with_suffix(aea.suffix + ".json").read_text())
    if dmg.is_file() and dmg_meta.is_file():
        rec = json.loads(dmg_meta.read_text())
        if rec.get("aea_sha256") == aea_meta["sha256"] and rec.get("size") == dmg.stat().st_size:
            print(f"[skip decrypt] {dmg.name} already present", flush=True)
            return dmg

    print(f"[decrypt] fetching AEA key for {aea.name}", flush=True)
    key_res = subprocess.run([IPSW_BIN, "fw", "aea", "--key", str(aea)], capture_output=True, text=True)
    keys = [ln.strip() for ln in key_res.stdout.splitlines() if ln.strip().startswith("base64:")]
    if key_res.returncode != 0 or len(keys) != 1:
        raise SystemExit(f"aea --key failed for {aea.name}: {key_res.stderr}")

    print(f"[decrypt] decrypting {aea.name} -> {dmg.name}", flush=True)
    dec_res = subprocess.run([IPSW_BIN, "fw", "aea", str(aea), "-o", str(OUT), "-b", keys[0]], capture_output=True, text=True)
    if dec_res.returncode != 0 or not dmg.is_file():
        raise SystemExit(f"aea decrypt failed for {aea.name}: {dec_res.stderr}")

    digest = sha256_file(dmg)
    dmg_meta.write_text(
        json.dumps(
            {
                "component": aea_meta["component"],
                "member": aea.name,
                "aea_sha256": aea_meta["sha256"],
                "size": dmg.stat().st_size,
                "sha256": digest,
            },
            indent=2,
        )
        + "\n"
    )
    print(f"[decrypted] {dmg.name} size={dmg.stat().st_size} sha256={digest}", flush=True)
    return dmg


def main():
    stream = RangeFile(URL)
    zf = zipfile.ZipFile(stream)
    for component, member in [("Cryptex1,SystemOS", "043-19485-102.dmg.aea"), ("OS", "043-18695-102.dmg.aea")]:
        aea = extract_member(zf, stream, component, member)
        decrypt_aea(aea)
    print("[ALL DONE] 22G100 DMGs fetched and decrypted successfully.", flush=True)


if __name__ == "__main__":
    main()
