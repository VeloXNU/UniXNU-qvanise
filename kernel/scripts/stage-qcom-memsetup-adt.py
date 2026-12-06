#!/usr/bin/env python3
"""Inject QcomMemorySetup /chosen properties into an Apple Device Tree (ADT).

Adds to /device-tree/chosen:
  - darwinboot-memory-outside      : zeroed 64-slot (1024-byte) (base, size) table
                                     filled by DarwinBoot's DarwinOutsideRanges()
  - darwinboot-memory-outside-kept : optional packed (base, size) pairs that
                                     QcomMemorySetup must keep excluded
  - qcom-memsetup-policy           : u32 policy (0=off, 1=all-available, 2=high-only)
  - qcom-memsetup-max-pa-bits      : u32 hardware OAS ceiling (default 36)

Preserves all existing ADT nodes and properties byte-for-byte.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path
from typing import Dict, List, Tuple

try:
    import tomllib
except ImportError:
    tomllib = None  # type: ignore

POLICY_MAP = {"off": 0, "all-available": 1, "high-only": 2}


def inspect_adt(tree: bytes) -> Dict[str, Tuple[int, int, int, Dict[str, bytes]]]:
    nodes: Dict[str, Tuple[int, int, int, Dict[str, bytes]]] = {}

    def walk(start: int, parent: str) -> int:
        prop_count, child_count = struct.unpack_from("<II", tree, start)
        offset = start + 8
        properties: Dict[str, bytes] = {}
        for _ in range(prop_count):
            name, size = struct.unpack_from("<32sI", tree, offset)
            offset += 36
            val_size = size & 0x7FFFFFFF
            properties[name.rstrip(b"\0").decode()] = tree[offset : offset + val_size]
            offset += (val_size + 3) & ~3
        name = properties["name"].rstrip(b"\0").decode()
        path = f"{parent}/{name}"
        props_end = offset
        for _ in range(child_count):
            offset = walk(offset, path)
        nodes[path] = (start, props_end, offset, properties)
        return offset

    if walk(0, "") != len(tree):
        raise ValueError("unexpected Apple device tree length")
    return nodes


def pack_prop(name: str, value: bytes) -> bytes:
    raw_name = name.encode("ascii")
    if len(raw_name) >= 32:
        raise ValueError(f"ADT property name too long: {name}")
    pad = (-len(value)) & 3
    return struct.pack("<32sI", raw_name, len(value)) + value + b"\x00" * pad


def parse_pairs(items: List[str]) -> bytes:
    buf = bytearray()
    for item in items:
        if ":" not in item:
            raise ValueError(f"Expected base:size pair, got: {item}")
        b_s, sz_s = item.split(":", 1)
        buf += struct.pack("<QQ", int(b_s, 0), int(sz_s, 0))
    return bytes(buf)


def stage_adt(
    base_bytes: bytes,
    outside_slots: int = 64,
    policy: str = "high-only",
    max_pa_bits: int = 36,
    kept_pairs: List[str] = (),
) -> bytes:
    if outside_slots < 1 or outside_slots > 128:
        raise ValueError(f"outside_slots must be 1..128, got {outside_slots}")
    if policy not in POLICY_MAP:
        raise ValueError(f"unknown policy: {policy}")

    paths = inspect_adt(base_bytes)
    chosen_path = "/device-tree/chosen"
    if chosen_path not in paths:
        raise ValueError("ADT missing /device-tree/chosen")

    chosen_start, chosen_props_end, _, chosen_props = paths[chosen_path]
    to_add: List[Tuple[str, bytes]] = [
        ("darwinboot-memory-outside", bytes(16 * outside_slots)),
        ("qcom-memsetup-policy", struct.pack("<I", POLICY_MAP[policy])),
        ("qcom-memsetup-max-pa-bits", struct.pack("<I", max_pa_bits)),
    ]
    if kept_pairs:
        to_add.append(("darwinboot-memory-outside-kept", parse_pairs(list(kept_pairs))))

    for prop_name, _ in to_add:
        if prop_name in chosen_props:
            raise ValueError(f"ADT /chosen already contains {prop_name}")

    blob = b"".join(pack_prop(k, v) for k, v in to_add)
    out = bytearray(base_bytes)
    prop_count, child_count = struct.unpack_from("<II", out, chosen_start)
    struct.pack_into("<II", out, chosen_start, prop_count + len(to_add), child_count)
    out[chosen_props_end:chosen_props_end] = blob

    # Strict round-trip validation
    updated = inspect_adt(bytes(out))
    if set(updated) != set(paths):
        raise ValueError("ADT node set changed unexpectedly")
    for path, (_, _, _, orig_props) in paths.items():
        new_props = updated[path][3]
        if path == chosen_path:
            for k, v in orig_props.items():
                if new_props.get(k) != v:
                    raise ValueError(f"Original /chosen property {k} mutated")
            for k, v in to_add:
                if new_props.get(k) != v:
                    raise ValueError(f"Inserted /chosen property {k} mismatch")
        elif new_props != orig_props:
            raise ValueError(f"Non-/chosen node {path} mutated")

    return bytes(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--input", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--config", type=Path, help="Optional memory_setup.toml from qcom-memsetup-probe")
    ap.add_argument("--outside-slots", type=int, default=64)
    ap.add_argument("--policy", choices=list(POLICY_MAP), default="all-available")
    ap.add_argument("--max-pa-bits", type=int, default=36)
    ap.add_argument("--kept", action="append", default=[], help="Extra base:size kept ranges")
    args = ap.parse_args()

    outside_slots = args.outside_slots
    policy = args.policy
    max_pa_bits = args.max_pa_bits
    kept = list(args.kept)

    if args.config is not None:
        if tomllib is None:
            raise SystemExit("Python 3.11+ tomllib required for --config")
        cfg = tomllib.loads(args.config.read_text(encoding="utf-8"))
        ms = cfg.get("payload", {}).get("memory_setup", {})
        outside_slots = int(ms.get("outside_slots", outside_slots))
        policy = str(ms.get("policy", policy))
        max_pa_bits = int(ms.get("max_pa_bits", max_pa_bits))
        if "splash_preserve" in ms and ms["splash_preserve"]:
            kept.append(str(ms["splash_preserve"]))
        kept.extend(str(x) for x in ms.get("extra_reserved", []))

    base_bytes = args.input.read_bytes()
    out_bytes = stage_adt(
        base_bytes,
        outside_slots=outside_slots,
        policy=policy,
        max_pa_bits=max_pa_bits,
        kept_pairs=kept,
    )
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out_bytes)
    sha = hashlib.sha256(out_bytes).hexdigest()
    print(f"Staged QcomMemorySetup ADT: {len(base_bytes)} -> {len(out_bytes)} bytes sha256={sha}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
