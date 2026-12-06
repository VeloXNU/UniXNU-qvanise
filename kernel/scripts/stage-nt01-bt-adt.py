#!/usr/bin/env python3
"""Add the NT01 WCN7850 Bluetooth node to the desktop-r18 ADT."""
import argparse
import hashlib
from pathlib import Path
import struct
import sys


EXPECTED_INPUT_SHA256 = "854c6f20957e7e76c656e5fb6bc48025891abbb0e4c604bc231abb8541c80206"


def inspect(tree: bytes) -> dict[str, tuple[int, int, int, dict[str, bytes]]]:
    nodes: dict[str, tuple[int, int, int, dict[str, bytes]]] = {}

    def walk(start: int, parent: str) -> int:
        prop_count, child_count = struct.unpack_from("<II", tree, start)
        offset = start + 8
        properties: dict[str, bytes] = {}
        for _ in range(prop_count):
            name, size = struct.unpack_from("<32sI", tree, offset)
            offset += 36
            properties[name.rstrip(b"\0").decode()] = tree[offset:offset + size]
            offset += (size + 3) & ~3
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


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kit", required=True, type=Path)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()

    base = args.input.read_bytes()
    actual_sha = hashlib.sha256(base).hexdigest()
    if actual_sha != EXPECTED_INPUT_SHA256:
        raise SystemExit(f"input ADT sha256 mismatch: {actual_sha} != {EXPECTED_INPUT_SHA256}")

    sys.path.insert(0, str(args.kit.resolve() / "vendor/unixnu-core/scripts"))
    from unixnu.devicetree import node

    paths = inspect(base)
    if "/device-tree/arm-io/bluetooth" in paths:
        raise SystemExit("input ADT already contains /device-tree/arm-io/bluetooth")
    _, _, arm_io_end, _ = paths["/device-tree/arm-io"]
    arm_io_start, _, _, _ = paths["/device-tree/arm-io"]

    expected_bt = {
        "name": b"bluetooth\0",
        "device_type": b"bluetooth\0",
        "compatible": b"qcom,wcn7850-bt\0",
        "transport-encoding": struct.pack("<I", 1),
        "transport-speed": struct.pack("<I", 3200000),
        "status": b"okay\0",
    }
    bt_node = node("bluetooth", [
        ("device_type", expected_bt["device_type"]),
        ("compatible", expected_bt["compatible"]),
        ("transport-encoding", expected_bt["transport-encoding"]),
        ("transport-speed", expected_bt["transport-speed"]),
        ("status", expected_bt["status"]),
    ])

    output = bytearray(base)
    arm_io_children, = struct.unpack_from("<I", output, arm_io_start + 4)
    struct.pack_into("<I", output, arm_io_start + 4, arm_io_children + 1)
    output[arm_io_end:arm_io_end] = bt_node

    updated = inspect(bytes(output))
    if set(updated) != set(paths) | {"/device-tree/arm-io/bluetooth"}:
        raise SystemExit("ADT node set mismatch after inserting bluetooth node")
    for path, (_, _, _, original_props) in paths.items():
        if updated[path][3] != original_props:
            raise SystemExit(f"original ADT properties changed at {path}")
    if updated["/device-tree/arm-io/bluetooth"][3] != expected_bt:
        raise SystemExit("inserted bluetooth ADT properties mismatch")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(bytes(output))
    out_sha = hashlib.sha256(output).hexdigest()
    print(f"Added /device-tree/arm-io/bluetooth to ADT: {len(base)} -> {len(output)} bytes sha256={out_sha}")


if __name__ == "__main__":
    main()
