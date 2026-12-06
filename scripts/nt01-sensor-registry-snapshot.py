#!/usr/bin/env python3
"""Reassemble an NT01 cold registry capture and append it to the verified addon."""
import argparse
import re
import runpy
import struct
from pathlib import Path


def snapshot(text):
    entries = {}
    chunks = {}
    ends = set()
    for line in text.splitlines():
        if match := re.search(r"NT01_REG_ENTRY (\d+) (\d+) (/\S+)$", line):
            inode, size, name = match.groups()
            if not name.startswith("/mnt/vendor/persist/sensors/") or any(p in ("", ".", "..") for p in name.split("/")[1:]):
                raise ValueError(f"Unexpected path {name}")
            key = int(inode)
            item = (name, int(size))
            if entries.setdefault(key, item) != item:
                raise ValueError(f"Conflicting entry {key}")
        elif match := re.search(r"NT01_REG_BYTES (\d+) (\d+) ([0-9a-f]+)$", line):
            inode, offset, hexdata = match.groups()
            key = (int(inode), int(offset))
            data = bytes.fromhex(hexdata)
            if chunks.setdefault(key, data) != data:
                raise ValueError(f"Conflicting bytes {key}")
        elif match := re.search(r"NT01_REG_END (\d+)$", line):
            ends.add(int(match[1]))
    if ends != {len(entries)} or not entries or len(entries) > 1024:
        raise ValueError("Incomplete registry capture")
    files = {}
    for inode, (name, size) in entries.items():
        data = b"".join(chunks.pop((inode, off)) for off in range(0, size, 96))
        if len(data) != size or size > 65536 or name in files:
            raise ValueError(f"Inconsistent registry file {name}")
        files[name] = data
    if chunks:
        raise ValueError("Unexpected trailing registry data")
    result = bytearray(b"NSR1")
    for name, data in sorted(files.items()):
        path = name.encode() + b"\0"
        result += struct.pack("<II", len(path), len(data)) + path + data
    return bytes(result), files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("log", "addon-tool", "base", "out"):
        parser.add_argument("--" + key, required=True, type=Path)
    args = parser.parse_args()
    if args.base.resolve() == args.out.resolve():
        parser.error("Choose a separate output file")
    data, files = snapshot(args.log.read_text(errors="replace"))
    archive = runpy.run_path(str(args.addon_tool))
    base = archive["read"](args.base)
    name = "sensors/registry-defaults.bin"
    if any(entry[0] == name for entry in base):
        raise ValueError("Base already contains registry defaults")
    combined = base + [(name, 0o644, data)]
    archive["write"](args.out, combined)
    if archive["read"](args.out) != combined:
        raise ValueError("Addon read-back mismatch")
    print(f"{len(files)} files, {len(data)} registry bytes")


if __name__ == "__main__":
    main()
