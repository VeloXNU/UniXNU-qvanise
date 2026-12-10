#!/usr/bin/env python3
"""Prepend J820AP to /device-tree/compatible in the desktop ADT for CoreAudio/MediaExperience routing."""
import argparse
import hashlib
from pathlib import Path
import struct

EXPECTED_INPUT_SHA256 = "1b65643af887e046ebba7b29ddf21c59a4a8001fbe229d6efcab2709321ee124"
EXPECTED_COMPAT = b"nubia,qvanise\x00qcom,sm8650\x00"
NEW_COMPAT = b"J820AP\x00nubia,qvanise\x00qcom,sm8650\x00"


def inspect(tree: bytes) -> dict[str, tuple[int, int, int, dict[str, tuple[int, int, bytes]]]]:
    nodes: dict[str, tuple[int, int, int, dict[str, tuple[int, int, bytes]]]] = {}

    def walk(start: int, parent: str) -> int:
        prop_count, child_count = struct.unpack_from("<II", tree, start)
        offset = start + 8
        properties: dict[str, tuple[int, int, bytes]] = {}
        for _ in range(prop_count):
            prop_start = offset
            name, raw_size = struct.unpack_from("<32sI", tree, offset)
            size = raw_size & 0x7FFFFFFF
            offset += 36
            val = tree[offset:offset + size]
            offset += (size + 3) & ~3
            properties[name.rstrip(b"\0").decode()] = (prop_start, offset, val)
        name = properties["name"][2].rstrip(b"\0").decode()
        path = f"{parent}/{name}"
        props_end = offset
        for _ in range(child_count):
            offset = walk(offset, path)
        nodes[path] = (start, props_end, offset, properties)
        return offset

    if walk(0, "") != len(tree):
        raise ValueError("unexpected Apple device tree length")
    return nodes


def pad4(val: bytes) -> bytes:
    rem = len(val) & 3
    return val + (b"\0" * (4 - rem) if rem else b"")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kit", required=False, type=Path, help="Optional nt01-kit path (unused, CLI parity)")
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()

    base = args.input.read_bytes()
    actual_sha = hashlib.sha256(base).hexdigest()
    if actual_sha != EXPECTED_INPUT_SHA256:
        raise SystemExit(f"input ADT sha256 mismatch: {actual_sha} != {EXPECTED_INPUT_SHA256}")

    paths = inspect(base)
    root_props = paths["/device-tree"][3]
    compat_start, compat_end, compat_val = root_props["compatible"]
    if compat_val != EXPECTED_COMPAT:
        raise SystemExit(f"unexpected /device-tree/compatible: {compat_val!r} != {EXPECTED_COMPAT!r}")

    new_prop = struct.pack("<32sI", b"compatible", len(NEW_COMPAT)) + pad4(NEW_COMPAT)
    output = bytearray(base)
    output[compat_start:compat_end] = new_prop

    updated = inspect(bytes(output))
    if set(updated) != set(paths):
        raise SystemExit("ADT node set changed unexpectedly")

    for path, (_, _, _, orig_props) in paths.items():
        upd_props = updated[path][3]
        if set(upd_props) != set(orig_props):
            raise SystemExit(f"ADT property keys changed at {path}")
        for k, (_, _, orig_v) in orig_props.items():
            upd_v = upd_props[k][2]
            if path == "/device-tree" and k == "compatible":
                if upd_v != NEW_COMPAT:
                    raise SystemExit(f"updated compatible mismatch: {upd_v!r}")
            elif upd_v != orig_v:
                raise SystemExit(f"unexpected property change at {path}/{k}")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(bytes(output))
    out_sha = hashlib.sha256(output).hexdigest()
    print(
        f"Prepended J820AP to /device-tree/compatible: {len(base)} -> {len(output)} bytes sha256={out_sha}"
    )


if __name__ == "__main__":
    main()
