#!/usr/bin/env python3
"""Validate locally extracted vendor firmware against proprietary-files.txt and generate C headers.

Generates:
  - kernel/gmu/firmware/FirmwareBytes.inc (LZ4-raw compressed Gmu, Sqe, Aqe arrays)
  - kernel/gmu/firmware/Nt01ZapImage.h (kNt01ZapMeta, kNt01ZapSeg1)
And stages SHA-256 verified copies of optional WCN7850 / Novatek firmware binaries.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import sys
from pathlib import Path


def parse_manifest(manifest_path: Path) -> dict[str, tuple[str, int]]:
    entries: dict[str, tuple[str, int]] = {}
    for raw in manifest_path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("|")
        if len(parts) < 3:
            continue
        rel, sha, size_s = parts[0].strip(), parts[1].strip().lower(), parts[2].strip()
        entries[rel] = (sha, int(size_s))
    return entries


def lz4_raw_compress(src: bytes) -> bytes:
    """Pure-Python LZ4 raw block compressor compatible with XNU lz4raw_decode_buffer."""
    n = len(src)
    if n == 0:
        return b""
    out = bytearray()
    hash_table: dict[bytes, int] = {}
    anchor = 0
    i = 0
    # Leave last 5 bytes as literals per LZ4 block format safety rules
    limit = max(0, n - 5)

    def emit_len(val: int) -> None:
        while val >= 255:
            out.append(255)
            val -= 255
        out.append(val)

    while i < limit:
        seq = src[i:i + 4]
        ref = hash_table.get(seq)
        hash_table[seq] = i
        if ref is not None and 0 < (i - ref) <= 65535 and src[ref:ref + 4] == seq:
            offset = i - ref
            # Extend match forward
            m_end = i + 4
            r_end = ref + 4
            while m_end < n - 5 and src[m_end] == src[r_end]:
                m_end += 1
                r_end += 1
            match_len = m_end - i - 4
            lit_len = i - anchor
            token = (min(lit_len, 15) << 4) | min(match_len, 15)
            out.append(token)
            if lit_len >= 15:
                emit_len(lit_len - 15)
            out.extend(src[anchor:i])
            out.append(offset & 0xFF)
            out.append((offset >> 8) & 0xFF)
            if match_len >= 15:
                emit_len(match_len - 15)
            i = m_end
            anchor = i
            if i < limit:
                hash_table[src[i - 2:i + 2]] = i - 2
            continue
        i += 1

    # Emit trailing literals
    lit_len = n - anchor
    out.append(min(lit_len, 15) << 4)
    if lit_len >= 15:
        emit_len(lit_len - 15)
    out.extend(src[anchor:n])
    return bytes(out)


def lz4_raw_decompress(src: bytes, expected_size: int) -> bytes:
    """Pure-Python LZ4 raw block decompressor matching XNU lz4raw_decode_buffer."""
    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                b = src[i]
                i += 1
                lit_len += b
                if b != 255:
                    break
        out.extend(src[i:i + lit_len])
        i += lit_len
        if i >= n:
            break
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        if offset == 0 or offset > len(out):
            raise ValueError(f"Invalid LZ4 offset {offset} at out_len={len(out)}")
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                b = src[i]
                i += 1
                match_len += b
                if b != 255:
                    break
        for _ in range(match_len):
            out.append(out[-offset])
    if len(out) != expected_size:
        raise ValueError(f"Decompressed size mismatch: {len(out)} != {expected_size}")
    return bytes(out)


def _format_hex_lines(data: bytes, *, per_line: int = 32, indent: str = "", space_after_comma: bool = False) -> str:
    sep = ", " if space_after_comma else ","
    lines = []
    for off in range(0, len(data), per_line):
        chunk = data[off:off + per_line]
        fmt = [f"0x{b:02x}" if space_after_comma else f"0x{b:x}" for b in chunk]
        trailing = "," if (off + per_line < len(data) or True) else ""
        lines.append(f"{indent}{sep.join(fmt)}{trailing}")
    return "\n".join(lines)


def generate_firmware_bytes_inc(gmu_raw: bytes, sqe_raw: bytes, aqe_raw: bytes) -> str:
    sections = []
    for sym, raw in (("Gmu", gmu_raw), ("Sqe", sqe_raw), ("Aqe", aqe_raw)):
        comp = lz4_raw_compress(raw)
        if lz4_raw_decompress(comp, len(raw)) != raw:
            raise RuntimeError(f"LZ4 self-check failed for {sym}")
        sections.append(
            f'alignas(16) __attribute__((section("__DATA_CONST,__const"))) static const uint8_t {sym}[]={{\n'
            f'{_format_hex_lines(comp, per_line=32, indent="", space_after_comma=False)}\n'
            f'}};\n'
            f'constexpr unsigned {sym}Bytes={len(raw)};'
        )
    return "\n".join(sections) + "\n"


def generate_zap_header(meta: bytes, seg1: bytes) -> str:
    return (
        "#pragma once\n"
        "#include <stdint.h>\n\n"
        f"static constexpr uint8_t kNt01ZapMeta[{len(meta)}] = {{\n"
        f"{_format_hex_lines(meta, per_line=16, indent='    ', space_after_comma=True)}\n"
        "};\n\n"
        f"static constexpr uint8_t kNt01ZapSeg1[{len(seg1)}] = {{\n"
        f"{_format_hex_lines(seg1, per_line=16, indent='    ', space_after_comma=True)}\n"
        "};\n"
    )


def _find_input_file(firmware_dir: Path, rel_target: str) -> Path | None:
    name = Path(rel_target).name
    candidates = [firmware_dir / rel_target, firmware_dir / name]
    for c in candidates:
        if c.is_file():
            return c
    matches = list(firmware_dir.rglob(name))
    return matches[0] if matches else None


def _verify_and_read(path: Path, expected_sha: str, expected_size: int) -> bytes:
    data = path.read_bytes()
    if len(data) != expected_size:
        raise ValueError(f"{path}: size {len(data)} != expected {expected_size}")
    actual_sha = hashlib.sha256(data).hexdigest()
    if actual_sha != expected_sha:
        raise ValueError(f"{path}: sha256 {actual_sha} != expected {expected_sha}")
    return data


def stage_all(repo_root: Path, firmware_dir: Path, *, require_all: bool = False) -> None:
    manifest = parse_manifest(repo_root / "proprietary-files.txt")

    adreno_keys = {
        "gmu": ".cache/firmware/adreno/a750_gmu.bin",
        "sqe": ".cache/firmware/adreno/a750_sqe.fw",
        "aqe": ".cache/firmware/adreno/a750_aqe.fw",
        "zap_meta": ".cache/firmware/adreno/a750_zap.mdt",
        "zap_seg1": ".cache/firmware/adreno/a750_zap.b01",
    }

    adreno_data: dict[str, bytes] = {}
    for k, rel in adreno_keys.items():
        exp_sha, exp_sz = manifest[rel]
        src = _find_input_file(firmware_dir, rel)
        if src is None:
            raise FileNotFoundError(f"Missing required Adreno firmware file {Path(rel).name} under {firmware_dir}")
        adreno_data[k] = _verify_and_read(src, exp_sha, exp_sz)

    fw_bytes_inc = generate_firmware_bytes_inc(adreno_data["gmu"], adreno_data["sqe"], adreno_data["aqe"])
    zap_h = generate_zap_header(adreno_data["zap_meta"], adreno_data["zap_seg1"])

    fw_out = repo_root / "kernel" / "gmu" / "firmware"
    fw_out.mkdir(parents=True, exist_ok=True)
    (fw_out / "FirmwareBytes.inc").write_text(fw_bytes_inc, encoding="utf-8")
    (fw_out / "Nt01ZapImage.h").write_text(zap_h, encoding="utf-8")
    print(f"[OK] Generated {fw_out / 'FirmwareBytes.inc'} and {fw_out / 'Nt01ZapImage.h'}")

    staged = 0
    for rel, (exp_sha, exp_sz) in manifest.items():
        if rel in adreno_keys.values():
            continue
        src = _find_input_file(firmware_dir, rel)
        if src is None:
            if require_all:
                raise FileNotFoundError(f"Missing firmware file {rel} under {firmware_dir}")
            continue
        _verify_and_read(src, exp_sha, exp_sz)
        dst = repo_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
        staged += 1
    print(f"[OK] Verified and staged {staged} additional vendor/policy binary file(s).")


def verify_roundtrip_from_headers(repo_root: Path, ref_headers_dir: Path, tmp_work: Path) -> None:
    """Test-only helper: extract bytes from existing headers into tmp_work and prove round-trip equality."""
    manifest = parse_manifest(repo_root / "proprietary-files.txt")
    fw_inc_text = (ref_headers_dir / "FirmwareBytes.inc").read_text(encoding="utf-8")
    zap_h_text = (ref_headers_dir / "Nt01ZapImage.h").read_text(encoding="utf-8")

    raw_dir = tmp_work / "raw_fw"
    raw_dir.mkdir(parents=True, exist_ok=True)
    out_root = tmp_work / "staged_repo"
    out_root.mkdir(parents=True, exist_ok=True)
    shutil.copy2(repo_root / "proprietary-files.txt", out_root / "proprietary-files.txt")

    orig_raw: dict[str, bytes] = {}
    for sym, fname, rel in (
        ("Gmu", "a750_gmu.bin", ".cache/firmware/adreno/a750_gmu.bin"),
        ("Sqe", "a750_sqe.fw", ".cache/firmware/adreno/a750_sqe.fw"),
        ("Aqe", "a750_aqe.fw", ".cache/firmware/adreno/a750_aqe.fw"),
    ):
        exp_sha, exp_sz = manifest[rel]
        m = re.search(rf"{sym}\[\]=\{{([^}}]+)\}}", fw_inc_text)
        if not m:
            raise ValueError(f"Missing {sym}[] in reference FirmwareBytes.inc")
        comp = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1)))
        raw = lz4_raw_decompress(comp, exp_sz)
        if hashlib.sha256(raw).hexdigest() != exp_sha:
            raise AssertionError(f"{sym} SHA-256 mismatch")
        (raw_dir / fname).write_bytes(raw)
        orig_raw[sym] = raw

    orig_zap: dict[str, bytes] = {}
    for sym, fname, rel in (
        ("kNt01ZapMeta", "a750_zap.mdt", ".cache/firmware/adreno/a750_zap.mdt"),
        ("kNt01ZapSeg1", "a750_zap.b01", ".cache/firmware/adreno/a750_zap.b01"),
    ):
        exp_sha, exp_sz = manifest[rel]
        m = re.search(rf"{sym}\[\d+\]\s*=\s*\{{([^}}]+)\}}", zap_h_text)
        if not m:
            raise ValueError(f"Missing {sym}[] in reference Nt01ZapImage.h")
        raw = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1)))
        if len(raw) != exp_sz or hashlib.sha256(raw).hexdigest() != exp_sha:
            raise AssertionError(f"{sym} size/SHA-256 mismatch")
        (raw_dir / fname).write_bytes(raw)
        orig_zap[sym] = raw

    stage_all(out_root, raw_dir, require_all=False)

    gen_fw = (out_root / "kernel" / "gmu" / "firmware" / "FirmwareBytes.inc").read_text(encoding="utf-8")
    gen_zap = (out_root / "kernel" / "gmu" / "firmware" / "Nt01ZapImage.h").read_text(encoding="utf-8")

    for sym in ("Gmu", "Sqe", "Aqe"):
        m = re.search(rf"{sym}\[\]=\{{([^}}]+)\}}", gen_fw)
        comp = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1)))
        decoded = lz4_raw_decompress(comp, len(orig_raw[sym]))
        assert decoded == orig_raw[sym], f"Round-trip mismatch for {sym}"
    for sym in ("kNt01ZapMeta", "kNt01ZapSeg1"):
        m = re.search(rf"{sym}\[\d+\]\s*=\s*\{{([^}}]+)\}}", gen_zap)
        decoded = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1)))
        assert decoded == orig_zap[sym], f"Round-trip mismatch for {sym}"
    print("ROUNDTRIP PASS: FirmwareBytes.inc and Nt01ZapImage.h payloads match 100% byte-for-byte.")


def main() -> int:
    parser = argparse.ArgumentParser(description="Stage and verify proprietary vendor firmware locally.")
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--firmware-dir", type=Path, help="Directory with extracted vendor firmware")
    parser.add_argument("--require-all", action="store_true", help="Fail if any optional WCN7850/Novatek/policy file is missing")
    parser.add_argument("--verify-roundtrip-from-headers", type=Path, help="Verify round-trip generation against reference headers dir in a temp folder")
    args = parser.parse_args()

    if args.verify_roundtrip_from_headers:
        import tempfile
        with tempfile.TemporaryDirectory() as td:
            verify_roundtrip_from_headers(args.repo_root, args.verify_roundtrip_from_headers, Path(td))
        return 0

    if not args.firmware_dir:
        parser.error("--firmware-dir is required unless --verify-roundtrip-from-headers is used")
    stage_all(args.repo_root, args.firmware_dir, require_all=args.require_all)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
