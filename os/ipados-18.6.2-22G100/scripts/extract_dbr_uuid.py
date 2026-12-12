#!/usr/bin/env python3
"""Extract the APFS Volume UUID(s) from a DBRDISK1 packed data seed."""
import struct
import sys
import uuid
from pathlib import Path

sys.path.insert(0, "../nt01-unixnu/UniXNU/drivers/DarwinBoot/Test")
import packed_ramdisk  # noqa: E402


def extract_uuids(dbr_path: Path) -> list[dict]:
    blob = dbr_path.read_bytes()
    logical, extents = packed_ramdisk.regions(blob)
    hits = []
    for off, view in extents:
        for pos in range(0, len(view), 4096):
            page = view[pos:pos + 4096]
            if len(page) == 4096 and page[32:36] == b"APSB":
                vol_uuid = str(uuid.UUID(bytes=bytes(page[240:256]))).upper()
                name_raw = bytes(page[704:704 + 64]).split(b"\x00", 1)[0].decode("utf-8", errors="replace")
                xid = struct.unpack_from("<Q", page, 16)[0]
                hits.append({"offset": off + pos, "xid": xid, "uuid": vol_uuid, "name": name_raw})
    print(f"DBR logical={logical} ({logical / (1024**3):.2f} GiB), raw={len(blob)} bytes, APSB hits={len(hits)}")
    for h in hits:
        print(f"  off={h['offset']:#x} xid={h['xid']} uuid={h['uuid']} name={h['name']!r}")
    return hits


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} DATA.dbr")
    extract_uuids(Path(sys.argv[1]))
