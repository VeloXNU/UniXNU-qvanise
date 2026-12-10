#!/usr/bin/env python3
"""Add /device-tree/arm-io/isp (camera-rear=1, camera-front=1) and /device-tree/product/camera to the desktop ADT."""
import argparse
import hashlib
from pathlib import Path
import struct
import sys


EXPECTED_INPUT_SHA256 = "b736dd4f62863b06705361013a5c4d2523c2460a6188a264ce2de2221d15575c"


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
    if "/device-tree/arm-io/isp" in paths:
        raise SystemExit("input ADT already contains /device-tree/arm-io/isp")
    if "/device-tree/product/camera" in paths:
        raise SystemExit("input ADT already contains /device-tree/product/camera")
    arm_io_start, _, arm_io_end, _ = paths["/device-tree/arm-io"]

    expected_isp = {
        "name": b"isp\0",
        "camera-rear": struct.pack("<I", 1),
        "camera-front": struct.pack("<I", 1),
    }
    isp_node = node("isp", [
        ("camera-rear", expected_isp["camera-rear"]),
        ("camera-front", expected_isp["camera-front"]),
    ])

    output = bytearray(base)
    arm_io_children, = struct.unpack_from("<I", output, arm_io_start + 4)
    struct.pack_into("<I", output, arm_io_start + 4, arm_io_children + 1)
    output[arm_io_end:arm_io_end] = isp_node

    mid_paths = inspect(bytes(output))
    product_start, product_props_end, product_end, product_props = mid_paths["/device-tree/product"]
    if "unique-model" in product_props:
        raise SystemExit("input ADT /device-tree/product already has unique-model")
    camera_node = node("camera", [])
    product_children, = struct.unpack_from("<I", output, product_start + 4)
    struct.pack_into("<I", output, product_start + 4, product_children + 1)
    output[product_end:product_end] = camera_node

    unique_model_val = b"J820AP\0"
    unique_model_prop = struct.pack("<32sI", b"unique-model", len(unique_model_val)) + unique_model_val + b"\0"
    product_nprops, = struct.unpack_from("<I", output, product_start)
    struct.pack_into("<I", output, product_start, product_nprops + 1)
    output[product_props_end:product_props_end] = unique_model_prop

    updated = inspect(bytes(output))
    if set(updated) != set(paths) | {"/device-tree/arm-io/isp", "/device-tree/product/camera"}:
        raise SystemExit("ADT node set mismatch after inserting camera nodes")
    for path, (_, _, _, original_props) in paths.items():
        if path == "/device-tree/product":
            if updated[path][3] != (original_props | {"unique-model": unique_model_val}):
                raise SystemExit(f"unexpected ADT properties at {path}")
        elif updated[path][3] != original_props:
            raise SystemExit(f"original ADT properties changed at {path}")
    if updated["/device-tree/arm-io/isp"][3] != expected_isp:
        raise SystemExit("inserted isp ADT properties mismatch")
    if updated["/device-tree/product/camera"][3] != {"name": b"camera\0"}:
        raise SystemExit("inserted product/camera ADT properties mismatch")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(bytes(output))
    out_sha = hashlib.sha256(output).hexdigest()
    print(
        f"Added /device-tree/arm-io/isp, /device-tree/product/camera, and unique-model=J820AP to ADT: "
        f"{len(base)} -> {len(output)} bytes sha256={out_sha}"
    )


if __name__ == "__main__":
    main()
