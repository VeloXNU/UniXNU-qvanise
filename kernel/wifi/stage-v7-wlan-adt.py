#!/usr/bin/env python3
"""Add the 24A446 wifid device-tree match to the exact desktop-v7 ADT."""
import argparse
import hashlib
from pathlib import Path
import struct
import sys


def property_bytes(name, value):
    return struct.pack("<32sI", name.encode(), len(value)) + value + bytes(-len(value) % 4)


def inspect(tree):
    nodes = {}

    def walk(start, parent):
        prop_count, child_count = struct.unpack_from("<II", tree, start)
        offset = start + 8
        properties = {}
        for _ in range(prop_count):
            name, size = struct.unpack_from("<32sI", tree, offset)
            offset += 36
            properties[name.rstrip(b"\0").decode()] = tree[offset:offset + size]
            offset += (size + 3) & ~3
        name = properties["name"].rstrip(b"\0").decode()
        path = parent + "/" + name
        props_end = offset
        for _ in range(child_count):
            offset = walk(offset, path)
        nodes[path] = (start, props_end, offset, properties)
        return offset

    if walk(0, "") != len(tree):
        raise ValueError("unexpected Apple device tree length")
    return nodes


def mac_address(chip_id):
    # WifiProbe.cpp: boardMac derives a stable locally administered unicast
    # address using FNV-1a over the little-endian unique-chip-id.
    if len(chip_id) < 8 or not any(chip_id[:8]):
        raise ValueError("the baseline has no stable chip identity")
    value = 0xcbf29ce484222325
    for byte in chip_id[:8]:
        value = ((value ^ byte) * 0x100000001b3) & ((1 << 64) - 1)
    raw = value.to_bytes(8, "little")
    return bytes([(raw[0] & 0xfe) | 2]) + raw[1:6]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kit", required=True, type=Path)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    base = args.input.read_bytes()
    if hashlib.sha256(base).hexdigest() != "fa6cfa55ca838439efd2bc48fd97809e1031cc57884f5f20e3e63c269a8c5c04":
        raise SystemExit("the input ADT does not match desktop-common v7")
    sys.path.insert(0, str(args.kit.resolve() / "vendor/unixnu-core/scripts"))
    from unixnu.devicetree import node

    paths = inspect(base)
    chosen, chosen_props, _, properties = paths["/device-tree/chosen"]
    arm_io, _, arm_io_end, _ = paths["/device-tree/arm-io"]
    if "mac-address-wifi0" in properties or "/device-tree/arm-io/wlan" in paths:
        raise SystemExit("the baseline already supplies a WLAN identity")
    mac = mac_address(properties["unique-chip-id"])
    wlan = node("wlan", [
        ("device_type", b"wlan\0"),
        ("compatible", b"qcom,wcn7850\0qcom,cnss-kiwi\0"),
        ("status", b"okay\0"),
        ("qcom,pci-vendor-id", struct.pack("<I", 0x17cb)),
        ("qcom,pci-device-id", struct.pack("<I", 0x1107)),
        ("qcom,pcie-root-complex", struct.pack("<I", 0)),
        ("local-mac-address", mac),
    ])

    output = bytearray(base)
    for count_offset in (chosen, arm_io + 4):
        count, = struct.unpack_from("<I", output, count_offset)
        struct.pack_into("<I", output, count_offset, count + 1)
    mac_property = property_bytes("mac-address-wifi0", mac)
    for offset, addition in sorted([(chosen_props, mac_property), (arm_io_end, wlan)], reverse=True):
        output[offset:offset] = addition
    updated = inspect(output)
    if set(updated) != set(paths) | {"/device-tree/arm-io/wlan"}:
        raise SystemExit("an original ADT node changed")
    for path, (_, _, _, original) in paths.items():
        expected = dict(original)
        if path == "/device-tree/chosen":
            expected["mac-address-wifi0"] = mac
        if updated[path][3] != expected:
            raise SystemExit(f"an original ADT property changed at {path}")
    with args.out.open("xb") as file:
        file.write(output)
    print(f"Added the WCN7850 advertisement to the v7 tree, {len(base)} -> {len(output)} bytes")


if __name__ == "__main__":
    main()
