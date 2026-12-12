#!/usr/bin/env python3
"""Extract & verify iPadOS 18.6.2 (22G100) ABI fixtures for Display, HID, and AES."""
from __future__ import annotations

import hashlib
import json
import pathlib
import struct
import sys

import capstone

sys.path.insert(0, "../nt01-unixnu/UniXNU/kits/XnuPrelink")
from kc_image import Image  # noqa: E402

ROOT = pathlib.Path(".")
KC_PATH = ROOT / "ipsw/22G100/kernelcache.decompressed"
REF_DIR = pathlib.Path("../nt01-kit/src/kernel/scripts")
OUT_DIR = ROOT / "hw/phase3b/abi"

NATIVE_LINK_ADDRESS = 0xFFFFFFF007004000
BASE_SERVICE_SLOTS = 168  # iOS 18 IOService base vtable slots (0..167)


def build_ranges(raw: bytes, cache: Image):
    ranges = []
    for eid, (_, at) in cache.entries.items():
        im = Image(raw, at)
        for seg in im.segments:
            ranges.append((seg["va"], seg["va"] + seg["size"], seg["fileoff"], eid, seg["name"]))
    return ranges


def read_va(raw: bytes, ranges, va: int, n: int) -> bytes:
    for s, e, f, _, _ in ranges:
        if s <= va and va + n <= e:
            return raw[f + (va - s) : f + (va - s) + n]
    raise ValueError(f"Unbacked VA {va:#x}..{va+n:#x}")


def extract_vtable(fixups: dict, vt_base: int, limit: int = 420) -> list[tuple[int, int]]:
    slots = []
    for s in range(limit):
        fp = fixups.get(vt_base + 8 * s)
        if not fp or not fp[1]:
            break
        if s > 0 and fp[3] == 0x3771:
            break
        slots.append((fp[0], fp[3]))
    return slots


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    raw = KC_PATH.read_bytes()
    kc_sha256 = hashlib.sha256(raw).hexdigest()
    cache = Image(raw)
    fixups = cache.fixups()
    ranges = build_ranges(raw, cache)
    slide = NATIVE_LINK_ADDRESS - cache.base
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)

    # Pure virtual stub address in 22G100: slot 212 of IOMobileFramebufferLegacy
    vt_fb = 0xFFFFFE0008063CB8
    slots_fb = extract_vtable(fixups, vt_fb)
    assert len(slots_fb) == 368, len(slots_fb)
    pure_target = slots_fb[212][0]

    # Verify instance size in IOMobileFramebufferLegacy MetaClass ctor (0xfffffe000a3efc60)
    ins_sz_word = struct.unpack_from("<I", read_va(raw, ranges, 0xFFFFFE000A3EFC60, 4), 0)[0]
    assert ins_sz_word & 0xFFE0001F == 0x52800003
    fb_inst_size = (ins_sz_word >> 5) & 0xFFFF
    assert fb_inst_size == 0x19C0, hex(fb_inst_size)

    # Verify width/height from slot 251 (getDisplayDimensions)
    w_insns = list(md.disasm(read_va(raw, ranges, slots_fb[251][0], 32), slots_fb[251][0]))
    assert w_insns[2].mnemonic == "ldr" and "#0x17c8" in w_insns[2].op_str, w_insns[2].op_str
    assert w_insns[5].mnemonic == "ldr" and "#0x17cc" in w_insns[5].op_str, w_insns[5].op_str

    # Verify surface_root (0x1718) and default_surface (0x1738) in create_default_fb_surface (slot 307)
    cd_code = read_va(raw, ranges, slots_fb[307][0], 700)
    cd_insns = list(md.disasm(cd_code, slots_fb[307][0]))
    assert any("#0x1718" in x.op_str and x.mnemonic == "ldr" for x in cd_insns)
    assert any("#0x1738" in x.op_str and x.mnemonic == "str" for x in cd_insns)

    # Verify IOSurface getters ( exact 12-byte code shapes )
    surf_getters = {
        "_native_legacy_surface_descriptor": (0xFFFFFE000A5741A4, "5f2403d5001840f9c0035fd6"),  # ldr x0, [x0, #0x30]
        "_native_legacy_surface_width":      (0xFFFFFE000A574298, "5f2403d5002c40f9c0035fd6"),  # ldr x0, [x0, #0x58]
        "_native_legacy_surface_height":     (0xFFFFFE000A5742A4, "5f2403d5003040f9c0035fd6"),  # ldr x0, [x0, #0x60]
        "_native_legacy_surface_stride":     (0xFFFFFE000A5742BC, "5f2403d5003440f9c0035fd6"),  # ldr x0, [x0, #0x68]
        "_native_legacy_surface_format":     (0xFFFFFE000A574280, "5f2403d5008040b9c0035fd6"),  # ldr w0, [x0, #0x80]
        "_native_legacy_surface_planes":     (0xFFFFFE000A5742EC, "5f2403d5009840b9c0035fd6"),  # ldr w0, [x0, #0x98]
    }
    checks = []
    for name, (va, expected_hex) in surf_getters.items():
        actual_hex = read_va(raw, ranges, va, 12).hex()
        assert actual_hex == expected_hex, f"{name}: {actual_hex} != {expected_hex}"
        checks.append([hex(va), actual_hex])

    # Map methods & leaves from 24A446 -> 22G100
    ref_fb = json.loads((REF_DIR / "legacy-display-24A446.json").read_text())
    ref_slots = [(int(t, 16), int(d, 16)) for t, d in ref_fb["slots"]]
    d18_to_slots: dict[int, list[int]] = {}
    for i, (_, d) in enumerate(slots_fb):
        d18_to_slots.setdefault(d, []).append(i)

    methods = {}
    for label, s27 in ref_fb["methods"].items():
        div = ref_slots[s27][1]
        cands = d18_to_slots.get(div, [])
        if len(cands) == 1:
            methods[label] = cands[0]
        else:
            # pure virtual slot supportedFrameInfo in 24A446[216] -> 22G100[214] (signed 0xbd70 in oracle)
            assert label == "supportedFrameInfo" and slots_fb[214][0] == pure_target
            methods[label] = 214

    leaves = []
    caller_div = {}
    for s27 in ref_fb["leaves"]:
        div = ref_slots[s27][1]
        cands = d18_to_slots.get(div, [])
        if len(cands) == 1:
            leaves.append(cands[0])
        elif s27 == 214:
            assert slots_fb[212][0] == pure_target
            leaves.append(212)
            caller_div["212"] = {"diversity": hex(div), "from_24A446_slot": s27}
        elif s27 == 257:
            assert slots_fb[247][0] == pure_target
            leaves.append(247)
            caller_div["247"] = {"diversity": hex(div), "from_24A446_slot": s27}
        else:
            raise SystemExit(f"Unmapped leaf slot {s27}")
    caller_div["214"] = {"diversity": hex(ref_slots[216][1]), "from_24A446_slot": 216}

    # Check family text range
    im_fb = Image(raw, cache.entries["com.apple.iokit.IOMobileGraphicsFamily"][1])
    fb_text_seg = next(s for s in im_fb.segments if s["name"] == "__TEXT_EXEC")

    legacy_out = {
        "kernelcache_sha256": kc_sha256,
        "build": "22G100",
        "collection_slide": hex(slide),
        "vtable": hex(vt_fb),
        "instance_size": hex(fb_inst_size),
        "base_slots": BASE_SERVICE_SLOTS,
        "pure_target": hex(pure_target),
        "family_text": [hex(fb_text_seg["va"]), hex(fb_text_seg["va"] + fb_text_seg["size"])],
        "slots": [[hex(t), hex(d)] for t, d in slots_fb],
        "methods": methods,
        "leaves": sorted(leaves),
        "bindings": {
            "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass": "0xfffffe000a3efc94",
            "__ZN25IOMobileFramebufferLegacyD2Ev": "0xfffffe000a3efcc8",
            "__ZN25IOMobileFramebufferLegacy10gMetaClassE": "0xfffffe000b2bb9f0",
            "__ZTV25IOMobileFramebufferLegacy": "0xfffffe0008063ca8",
            "_native_legacy_surface_descriptor": "0xfffffe000a5741a4",
            "_native_legacy_surface_width": "0xfffffe000a574298",
            "_native_legacy_surface_height": "0xfffffe000a5742a4",
            "_native_legacy_surface_stride": "0xfffffe000a5742bc",
            "_native_legacy_surface_format": "0xfffffe000a574280",
            "_native_legacy_surface_planes": "0xfffffe000a5742ec",
            "_native_legacy_vsync_notify": "0xfffffe000a3fa464",
            "_native_legacy_surface_create": "0xfffffe000a583e0c",
            "_native_legacy_surface_allocate": "0xfffffe000a570d5c",
        },
        "checks": checks,
        "display": {
            "current": 0x1668,
            "head": 0x1670,
            "tail": 0x1678,
            "vsync_clients": 0x16E0,
            "width": 0x17C8,
            "height": 0x17CC,
            "default_surface": 0x1738,
            "surface_root": 0x1718,
        },
        "request": {
            "rect0": 0x11,
            "rect1": 0x51,
            "masks": 0x318,
            "options": 0x324,
            "dims": 0x330,
            "surfaces": 0xA48,
            "next": 0xC00,
            "prev": 0xC08,
        },
        "caller_diversity": caller_div,
    }
    (OUT_DIR / "legacy-display-22G100.json").write_text(json.dumps(legacy_out, indent=1) + "\n")

    # 2. HID Device fixture (0xfffffe000804bd10, 207 slots, instance_size=0xd0)
    vt_hid = 0xFFFFFE000804BD10
    slots_hid = extract_vtable(fixups, vt_hid)
    assert len(slots_hid) == 207, len(slots_hid)
    hid_out = {
        "kernelcache_sha256": kc_sha256,
        "build": "22G100",
        "collection_slide": hex(slide),
        "vtable": hex(vt_hid),
        "instance_size": "0xd0",
        "base_slots": BASE_SERVICE_SLOTS,
        "pure_target": hex(pure_target),
        "slots": [[hex(t), hex(d)] for t, d in slots_hid],
        "bindings": {
            "__ZN11IOHIDDeviceC2EPK11OSMetaClass": "0xfffffe000a33f828",
            "__ZN11IOHIDDeviceD2Ev": "0xfffffe000a33f85c",
            "__ZN11IOHIDDevice10gMetaClassE": "0xfffffe000b2b10d8",
            "__ZTV11IOHIDDevice": "0xfffffe000804bd00",
        },
    }
    (OUT_DIR / "hid-device-22G100.json").write_text(json.dumps(hid_out, indent=1) + "\n")

    # 3. Software AES fixture (0xfffffe000801c9e0, 181 slots, instance_size=0x120)
    vt_aes = 0xFFFFFE000801C9E0
    slots_aes = extract_vtable(fixups, vt_aes)
    assert len(slots_aes) == 181, len(slots_aes)
    aes_out = {
        "kernelcache_sha256": kc_sha256,
        "build": "22G100",
        "collection_slide": hex(slide),
        "vtable": hex(vt_aes),
        "instance_size": "0x120",
        "base_slots": BASE_SERVICE_SLOTS,
        "pure_target": hex(pure_target),
        "slots": [[hex(t), hex(d)] for t, d in slots_aes],
        "bindings": {
            "__ZN16IOAESAcceleratorC2EPK11OSMetaClass": "0xfffffe000a2519b0",
            "__ZN16IOAESAcceleratorD2Ev": "0xfffffe000a251a18",
            "__ZN16IOAESAccelerator10gMetaClassE": "0xfffffe000b2ae240",
            "__ZTV16IOAESAccelerator": "0xfffffe000801c9d0",
        },
    }
    (OUT_DIR / "software-aes-22G100.json").write_text(json.dumps(aes_out, indent=1) + "\n")

    print("EXTRACTED ALL 3 22G100 ABI FIXTURES OK:")
    print(f"  legacy-display-22G100.json: {len(slots_fb)} slots, size={hex(fb_inst_size)}, methods={len(methods)}, leaves={leaves}")
    print(f"  display={legacy_out['display']}")
    print(f"  request={legacy_out['request']}")
    print(f"  hid-device-22G100.json: {len(slots_hid)} slots, size=0xd0")
    print(f"  software-aes-22G100.json: {len(slots_aes)} slots, size=0x120")


if __name__ == "__main__":
    main()
