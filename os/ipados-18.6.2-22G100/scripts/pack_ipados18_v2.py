#!/usr/bin/env python3
"""Pack iPadOS 18 (22G100) Guard-wrapped boot image using Android Boot Header v2 + stock active.dtb."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

KIT_ROOT = Path("../nt01-kit")
sys.path.insert(0, str(KIT_ROOT))

from kit.adt import inspect_adt_bytes  # noqa: E402
from kit.bootargs_codec import encode_boot_args  # noqa: E402
from kit.store import materialize_blobs, verify_manifest  # noqa: E402

ROOT = Path(".")
DEFAULT_BOOT_ARGS = (
    "debug=0x14e uefi-watchdog=1 autoreset=180 pmgr=2 use_contiguous_hint=0 "
    "kt_fixed_zones=120 pgz=0 -no_slto_panic smp=1 armcpu-spi-ipi=1 armcpu-self-ipi=1 "
    "armcpu-edge=1 timebase-hz=24000000 native-source-storage=1 native-ufs-root=1 "
    "storage-probe=1 qcom-usb-debug=1 qcom-usb-ctl=1 -enable_kprintf_spam "
    "data-persist=2 data-reset=1 disable-watchdogd=1 lite=1 log=0 usblink=1 vc-text=1 "
    "gpu-addon=0 -v serial=3"
)

PAGE = 4096
BOOT_HDR_V2_FMT = "<8s10I16s512s32s1024sIQIIQ"
assert struct.calcsize(BOOT_HDR_V2_FMT) == 1660


def pad_page(data: bytes, page: int = PAGE) -> bytes:
    rem = len(data) % page
    return data if rem == 0 else data + b"\x00" * (page - rem)


def run_checked(cmd: list[str], *, env: dict[str, str] | None = None, log_file: Path | None = None) -> str:
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if log_file is not None:
        log_file.write_text((proc.stdout or "") + (proc.stderr or ""), encoding="utf-8")
    if proc.returncode != 0:
        raise SystemExit(f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{(proc.stderr or proc.stdout).strip()}")
    return proc.stdout


def build_v2_header(kernel: bytes, dtb: bytes, os_version: int = 0x220001AC) -> bytes:
    h = hashlib.sha1()
    h.update(kernel)
    h.update(struct.pack("<I", len(kernel)))
    h.update(b"")
    h.update(struct.pack("<I", 0))
    h.update(b"")
    h.update(struct.pack("<I", 0))
    h.update(dtb)
    h.update(struct.pack("<I", len(dtb)))
    img_id = h.digest().ljust(32, b"\x00")

    hdr = struct.pack(
        BOOT_HDR_V2_FMT,
        b"ANDROID!",
        len(kernel),      # kernel_size
        0xA8000000,       # kernel_addr
        0,                # ramdisk_size
        0xB760C000,       # ramdisk_addr
        0,                # second_size
        0,                # second_addr
        0xB740B000,       # tags_addr
        PAGE,             # page_size
        2,                # header_version
        os_version,       # os_version
        b"",              # name
        b"",              # cmdline
        img_id,           # id
        b"",              # extra_cmdline
        0,                # recovery_dtbo_size
        0,                # recovery_dtbo_offset
        1660,             # header_size
        len(dtb),         # dtb_size
        0xB740B000,       # dtb_addr
    )
    return pad_page(hdr)


def compile_reloc_guard(constants: dict[str, int], disasm_out: Path) -> bytes:
    """Compile isolated FDT-relocating Nt01MuEntry.S + Nt01MuGuard.c cleanly with zero relocations."""
    entry_s = ROOT / "hw/src-overrides/guard/Nt01MuEntry.S"
    guard_c = KIT_ROOT / "src/board/firmware/Nt01MuGuard.c"
    if not entry_s.is_file() or not guard_c.is_file():
        raise SystemExit(f"Missing guard source: {entry_s} or {guard_c}")

    flags = [
        "--target=aarch64-none-elf", "-ffreestanding", "-fno-builtin", "-fpie",
        "-fno-stack-protector", "-mgeneral-regs-only", "-fno-asynchronous-unwind-tables",
        "-Wall", "-Wextra", "-Werror", "-Os",
    ]
    defs = [f"-D{k}={v}" for k, v in constants.items()] + ["-DNT01_GUARD_RELOCATE_FDT=1"]
    with tempfile.TemporaryDirectory(prefix="p18-reloc-guard-") as td:
        work = Path(td)
        objs: list[str] = []
        for src in (entry_s, guard_c):
            obj = work / f"{src.name}.o"
            subprocess.run(["clang-20", *flags, *defs, "-c", str(src), "-o", str(obj)], check=True)
            objs.append(str(obj))
        ld_script = work / "guard.ld"
        ld_script.write_text("ENTRY(ProbeEntry)\nSECTIONS { . = 0; .probe : { *(.text.entry) *(.text*) *(.rodata*) } }\n")
        elf = work / "guard.elf"
        subprocess.run(["ld.lld-20", "-T", str(ld_script), "--no-undefined", *objs, "-o", str(elf)], check=True)
        relocs = subprocess.check_output(["llvm-readelf-20", "-r", str(elf)], text=True)
        if "There are no relocations" not in relocs:
            raise SystemExit(f"Relocating guard has unresolved relocations:\n{relocs}")
        disasm_out.parent.mkdir(parents=True, exist_ok=True)
        disasm = subprocess.check_output(["llvm-objdump-20", "-d", str(elf)], text=True)
        disasm_out.write_text(disasm, encoding="utf-8")
        bin_path = work / "guard.bin"
        subprocess.run(["llvm-objcopy-20", "-O", "binary", "-j", ".probe", str(elf), str(bin_path)], check=True)
        code = bin_path.read_bytes()

    if len(code) > 8192:
        raise SystemExit(f"Relocating guard size {len(code)} exceeds GUARD_BYTES (8192)")
    smc = bytes.fromhex("030000d4")
    smc_sites = [off for off in range(0, len(code) - 3, 4) if code[off:off + 4] == smc]
    if len(smc_sites) != 7:
        raise SystemExit(f"Relocating guard SMC count mismatch: expected 7, got {len(smc_sites)}")
    return code


def patch_adt_u32_prop(buf: bytearray, target_path: str, prop_name: str, old_val: int, new_val: int) -> None:
    """Walk an Apple Device Tree blob in-place and update one uint32 property."""
    hits = 0

    def walk(off: int, path: str = "") -> int:
        nonlocal hits
        nprop, nchild = struct.unpack_from("<II", buf, off)
        off += 8
        props: list[tuple[str, int, int]] = []
        node_name = None
        for _ in range(nprop):
            pname = bytes(buf[off : off + 32]).split(b"\x00", 1)[0].decode("ascii", "replace")
            sz = struct.unpack_from("<I", buf, off + 32)[0] & 0x7FFFFFFF
            val_off = off + 36
            if pname == "name":
                node_name = bytes(buf[val_off : val_off + sz]).split(b"\x00", 1)[0].decode("ascii", "replace")
            props.append((pname, val_off, sz))
            off = (val_off + sz + 3) & ~3
        cur = f"{path}/{node_name}"
        for pname, val_off, sz in props:
            if cur == target_path and pname == prop_name:
                if sz != 4:
                    raise SystemExit(f"{cur}.{pname} expected 4 bytes, got {sz}")
                cur_val = struct.unpack_from("<I", buf, val_off)[0]
                if cur_val != old_val:
                    raise SystemExit(f"{cur}.{pname} expected 0x{old_val:x}, got 0x{cur_val:x}")
                struct.pack_into("<I", buf, val_off, new_val)
                hits += 1
        for _ in range(nchild):
            off = walk(off, cur)
        return off

    walk(0)
    if hits != 1:
        raise SystemExit(f"Expected 1 hit for {target_path}.{prop_name}, got {hits}")


def upsert_adt_props(adt_bytes: bytes, target_path: str, extra_props: list[tuple[str, bytes]]) -> tuple[bytes, int]:
    """Parse an Apple Device Tree blob, upsert properties at target_path, and re-serialize."""

    def parse_node(buf: bytes, off: int) -> tuple[list[tuple[bytes, int, bytes]], list[tuple], int]:
        nprop, nchild = struct.unpack_from("<II", buf, off)
        off += 8
        props: list[tuple[bytes, int, bytes]] = []
        for _ in range(nprop):
            raw_name = buf[off : off + 32]
            raw_len = struct.unpack_from("<I", buf, off + 32)[0]
            sz = raw_len & 0x7FFFFFFF
            val = buf[off + 36 : off + 36 + sz]
            props.append((raw_name, raw_len, val))
            off = (off + 36 + sz + 3) & ~3
        children = []
        for _ in range(nchild):
            child, off = parse_node(buf, off)
            children.append(child)
        return (props, children), off

    def serialize_node(node: tuple[list[tuple[bytes, int, bytes]], list[tuple]], out: bytearray) -> None:
        props, children = node
        out.extend(struct.pack("<II", len(props), len(children)))
        for raw_name, raw_len, val in props:
            out.extend(raw_name)
            out.extend(struct.pack("<I", raw_len))
            out.extend(val)
            pad = (-len(val)) & 3
            if pad:
                out.extend(b"\x00" * pad)
        for child in children:
            serialize_node(child, out)

    root, consumed = parse_node(adt_bytes, 0)
    if consumed != len(adt_bytes):
        raise SystemExit(f"ADT trailing bytes: parsed {consumed} != {len(adt_bytes)}")
    rt = bytearray()
    serialize_node(root, rt)
    if bytes(rt) != adt_bytes:
        raise SystemExit("ADT round-trip serialization mismatch before modification")

    hits = 0
    final_prop_count = 0

    def walk_mutate(node: tuple[list[tuple[bytes, int, bytes]], list[tuple]], path: str = "") -> None:
        nonlocal hits, final_prop_count
        props, children = node
        node_name = None
        for raw_name, _, val in props:
            pname = raw_name.split(b"\x00", 1)[0].decode("ascii", "replace")
            if pname == "name":
                node_name = val.split(b"\x00", 1)[0].decode("ascii", "replace")
                break
        cur = f"{path}/{node_name}" if node_name is not None else path
        if cur == target_path:
            hits += 1
            for pname, pval in extra_props:
                pname_b = pname.encode("ascii")
                if len(pname_b) >= 32:
                    raise SystemExit(f"ADT property name too long: {pname!r}")
                raw_name_new = pname_b.ljust(32, b"\x00")
                replaced = False
                for idx, (existing_raw, _, _) in enumerate(props):
                    if existing_raw.split(b"\x00", 1)[0] == pname_b:
                        props[idx] = (existing_raw, len(pval), pval)
                        replaced = True
                        break
                if not replaced:
                    props.append((raw_name_new, len(pval), pval))
            final_prop_count = len(props)
        for child in children:
            walk_mutate(child, cur)

    walk_mutate(root)
    if hits != 1:
        raise SystemExit(f"Expected 1 hit for {target_path}, got {hits}")

    out = bytearray()
    serialize_node(root, out)
    return bytes(out), final_prop_count


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=ROOT / "hw/probes/p2-bootv2")
    ap.add_argument("--boot-args", default=DEFAULT_BOOT_ARGS)
    ap.add_argument("--tag", default=None)
    ap.add_argument("--os-version", type=lambda x: int(x, 0), default=0x220001AC)
    ap.add_argument("--relocate-fdt", action=argparse.BooleanOptionalAction, default=True)
    ap.add_argument("--kernel", type=Path, default=ROOT / "hw/build/kernel.macho")
    ap.add_argument("--trustcache", type=Path, default=ROOT / "ipsw/22G100/trustcache.bundle")
    ap.add_argument("--gpuaddon", type=Path, default=None)
    ap.add_argument("--adt-product-perf", action=argparse.BooleanOptionalAction, default=True)
    ap.add_argument("--adt-astc", action=argparse.BooleanOptionalAction, default=False)
    ap.add_argument("--compress-boot-args", action="store_true")
    args = ap.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    payload_dir = out / "payloads"
    fw_dir = out / "firmware"
    wrapped_dir = out / "wrapped"
    for d in (payload_dir, fw_dir):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True)
    if wrapped_dir.exists():
        shutil.rmtree(wrapped_dir)

    kernel_macho = args.kernel.resolve()
    trustcache = args.trustcache.resolve()
    vroot = ROOT / "hw/inputs/root-policies.bin"
    initrd = ROOT / "hw/inputs/data-22G100.dbr"
    for p in (kernel_macho, trustcache, vroot, initrd):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")
    if args.gpuaddon is not None and not args.gpuaddon.is_file():
        raise SystemExit(f"Missing required gpuaddon: {args.gpuaddon}")

    # 1. Materialize & patch ADT from desktop-common manifest
    adt_manifest = verify_manifest(KIT_ROOT, "manifest:adt/audio-mic-fix-adt-v1", "adt")
    fw_manifest = verify_manifest(KIT_ROOT, "manifest:firmware/qcom-usblink-r35-83d5588", "firmware")

    with tempfile.TemporaryDirectory(prefix="p18-v2-adt-") as td:
        tmp = Path(td)
        adt_src = materialize_blobs(KIT_ROOT, adt_manifest, tmp)["kernel.macho.adt"].read_bytes()

    replacements = [
        (b"2F8E6EED-68D5-4261-B8A3-12571BAA2DD4", b"CD7FC850-B3EC-4738-983F-1631D0CF88B4", 1),
        (b"J820AP\x00", b"J720AP\x00", 3),
        (b"iPad17,3\x00", b"iPad16,5\x00", 1),
        (b"J820\x00", b"J720\x00", 1),
    ]
    adt_patched = adt_src
    for old_bytes, new_bytes, expected_count in replacements:
        assert len(old_bytes) == len(new_bytes)
        actual_count = adt_patched.count(old_bytes)
        if actual_count != expected_count:
            raise SystemExit(f"Expected {expected_count} occurrences of {old_bytes!r} in ADT, got {actual_count}")
        adt_patched = adt_patched.replace(old_bytes, new_bytes)

    adt_buf = bytearray(adt_patched)
    patch_adt_u32_prop(adt_buf, "/device-tree/chosen", "chip-id", 0x8142, 0x8132)
    adt_patched = bytes(adt_buf)
    if args.adt_product_perf or args.adt_astc:
        extra_product_props: list[tuple[str, bytes]] = []
        if args.adt_product_perf:
            extra_product_props.extend([
                ("device-perf-memory-class", struct.pack("<I", 8)),
                ("ui-background-quality", struct.pack("<I", 100)),
                ("ui-weather-quality", struct.pack("<I", 100)),
            ])
        if args.adt_astc:
            extra_product_props.extend([
                ("graphics-featureset-class", b"APPLE2\x00"),
                ("graphics-featureset-fallbacks", b"APPLE2:MTL2,2\x00"),
            ])
        adt_patched, prod_nprops = upsert_adt_props(adt_patched, "/device-tree/product", extra_product_props)
        print(f"[adt] /device-tree/product props={prod_nprops} added={[k for k, _ in extra_product_props]}")
    adt_info = inspect_adt_bytes(adt_patched)
    print(f"[adt] patched model=iPad16,5 target=J720/J720AP chip-id=0x8132 xnu_window_mib={adt_info['xnu_window_mib']}, required={adt_info['required_all']}")

    # 2. Populate payload directory & unixnu.toml
    shutil.copy2(kernel_macho, payload_dir / "kernel.macho")
    (payload_dir / "kernel.macho.adt").write_bytes(adt_patched)
    shutil.copy2(trustcache, payload_dir / "kernel.macho.trustcache")
    shutil.copy2(vroot, payload_dir / "kernel.macho.vroot")
    shutil.copy2(initrd, payload_dir / "kernel.macho.initrd")
    if args.gpuaddon is not None:
        addon_bytes = args.gpuaddon.read_bytes()
        if len(addon_bytes) < 24 or addon_bytes[:8] != b"NGPUADD2" or struct.unpack_from("<Q", addon_bytes, 16)[0] != len(addon_bytes):
            raise SystemExit(f"Invalid NGPUADD2 gpuaddon: {args.gpuaddon}")
        (payload_dir / "kernel.macho.gpuaddon").write_bytes(addon_bytes)
    else:
        (payload_dir / "kernel.macho.gpuaddon").write_bytes(struct.pack("<8sIIQ", b"NGPUADD2", 0, 0, 24))

    wire_boot_args = args.boot_args
    if args.compress_boot_args:
        wire_boot_args = encode_boot_args(args.boot_args)
        print(f"[boot-args] compressed plain={len(args.boot_args)} wire={len(wire_boot_args)}")
    if len(wire_boot_args.encode("ascii")) >= 1024:
        raise SystemExit(f"boot-args too long ({len(wire_boot_args)} bytes)")
    toml_path = out / "unixnu.toml"
    toml_path.write_text(
        "version = 1\n"
        "[boot]\n"
        "timeout = 1\n"
        'default = "xnu"\n'
        "[kits]\n"
        "autoload = false\n"
        "[[entry]]\n"
        'id = "xnu"\n'
        'title = "qvanise iPadOS 18.6.2 (22G100) Phase 3A v2"\n'
        'type = "xnu"\n'
        'path = "Payloads/kernel.macho"\n'
        f'args = "{wire_boot_args}"\n'
        "[[entry]]\n"
        'id = "reset"\n'
        'title = "Restart"\n'
        'type = "action"\n'
        'action = "reset"\n'
        "[[entry]]\n"
        'id = "shutdown"\n'
        'title = "Power off"\n'
        'type = "action"\n'
        'action = "shutdown"\n',
        encoding="utf-8",
    )

    src_root = KIT_ROOT / "src"
    make_fat = src_root / "board/scripts/make-payload-fat.py"
    check_disp = src_root / "kernel/check-display.py"
    unique_tag_py = src_root / "unique-tag.py"
    build_mu_entry = src_root / "board/scripts/build-mu-entry.py"
    verify_split = src_root / "verify-guard-split.py"
    layout_toml = src_root / "layout.toml"
    capture_dir = (KIT_ROOT / "vendor/capture-nt01-1.0.31").resolve()
    unixnu_scripts = (KIT_ROOT / "vendor/unixnu-core/scripts").resolve()

    payload_img = out / "payload.img"
    run_checked([
        "python3", str(make_fat),
        "--payload-dir", str(payload_dir),
        "--toml", str(toml_path),
        "--out", str(payload_img),
        "--force",
    ])
    run_checked(["python3", str(check_disp), str(payload_img)])

    fw_paths = materialize_blobs(KIT_ROOT, fw_manifest, fw_dir)
    fat_bytes = payload_img.stat().st_size
    fat_sha = hashlib.sha256(payload_img.read_bytes()).hexdigest()
    inputs_doc = json.loads(fw_paths["baseline-inputs.json"].read_text(encoding="utf-8"))
    if inputs_doc["payload"]["fat_bytes"] != fat_bytes:
        raise SystemExit(f"FAT bytes mismatch: expected {inputs_doc['payload']['fat_bytes']}, got {fat_bytes}")
    inputs_doc["payload"]["fat_sha256"] = fat_sha
    if "DarwinBoot.efi" in fw_paths:
        inputs_doc["darwinboot_sha256"] = hashlib.sha256(fw_paths["DarwinBoot.efi"].read_bytes()).hexdigest()
    (fw_dir / "first-entry-inputs.json").write_text(json.dumps(inputs_doc, indent=2) + "\n", encoding="utf-8")

    tag = args.tag or run_checked(["python3", str(unique_tag_py)]).strip()
    (out / "run-tag.txt").write_text(tag + "\n", encoding="utf-8")

    wrap_env = dict(
        os.environ,
        PYTHONPATH=str(unixnu_scripts),
        NT01_ALLOW_CAPTURED_RAM="1",
        NT01_CAPTURE_DIR=str(capture_dir),
        PYTHONDONTWRITEBYTECODE="1",
    )
    run_checked(
        [
            "python3", str(build_mu_entry),
            str(capture_dir / "boot-a-fastboot-control.img"),
            str(fw_paths["SILICIUM_UEFI.fd"]),
            str(capture_dir),
            str(capture_dir / "handoff-telemetry"),
            str(layout_toml),
            str(wrapped_dir),
            "--ram-fat", str(payload_img),
            "--guard-define", "NT01_GUARD_CHECKPOINT=1",
            "--guard-define", "NT01_GUARD_CHECKPOINT_REGS=1",
            "--guard-define", "NT01_GUARD_CHECKPOINT_FDT=1",
            "--guard-define", "CHECKPOINT_BASE=0xd7f80000",
            "--guard-define", f"NT01_RUN_TAG={tag}",
            "--guard-define", "SPLASH_BYTES=0",
            "--guard-define", "SPLASH_BARS=0",
            "--guard-define", "NT01_GUARD_SKIP_VALIDATION=1",
        ],
        env=wrap_env,
        log_file=out / "wrap.log",
    )

    wrapped_img = wrapped_dir / "nt01-mu-guard.host-only.img"
    run_checked(
        ["python3", str(verify_split), str(wrapped_img)],
        env=wrap_env,
        log_file=out / "guard-doorbell-tests.log",
    )

    gm_path = wrapped_dir / "guard-manifest.json"
    guard_manifest = json.loads(gm_path.read_text(encoding="utf-8"))
    consts = guard_manifest.get("constants", {})
    if consts.get("WDT_BARK_MS") != 30000 or consts.get("WDT_BITE_MS") != 45000:
        raise SystemExit(
            f"SAFETY VIOLATION: Guard WDT constants mismatch: "
            f"WDT_BARK_MS={consts.get('WDT_BARK_MS')}, WDT_BITE_MS={consts.get('WDT_BITE_MS')}"
        )

    # 3. Extract raw kernel payload, optionally splice relocating guard, and repack as Boot Header v2 + stock active.dtb
    v4_bytes = wrapped_img.read_bytes()
    v4_ksize, _, _, _, _, _, _, _, v4_ver = struct.unpack_from("<9I", v4_bytes, 8)
    if v4_bytes[:8] != b"ANDROID!" or v4_ver not in (2, 4):
        raise SystemExit(f"Unexpected wrapped image header: magic={v4_bytes[:8]!r}, ver={v4_ver}")
    if v4_ver == 2 and consts.get("NT01_GUARD_RELOCATE_FDT") == 1:
        print(
            f"PACK_V2_OK tag={tag} img={wrapped_img} ({len(v4_bytes)} bytes) "
            f"kernel={v4_ksize} dtb={guard_manifest.get('dtb_bytes', 0)} os_version={guard_manifest.get('os_version', hex(args.os_version))} "
            f"relocate_fdt=True (prebuilt v2) guard_bytes={guard_manifest['guard_bytes']}"
        )
        print(f"WDT_BARK_MS={consts['WDT_BARK_MS']} WDT_BITE_MS={consts['WDT_BITE_MS']} (verify-guard-split PASS)")
        return
    if v4_ver != 4:
        raise SystemExit(f"Unexpected v4 wrapped image header: magic={v4_bytes[:8]!r}, ver={v4_ver}")
    kernel_blob = bytearray(v4_bytes[PAGE:PAGE + v4_ksize])
    if len(kernel_blob) != v4_ksize:
        raise SystemExit("Truncated kernel blob in wrapped v4 image")

    if args.relocate_fdt:
        guard_rva = int(guard_manifest["guard_rva"], 0)
        reloc_guard = compile_reloc_guard(consts, out / "evidence/guard-reloc.disasm.txt")
        kernel_blob[guard_rva:guard_rva + 8192] = reloc_guard.ljust(8192, b"\x00")
        guard_manifest["guard_bytes"] = len(reloc_guard)
        guard_manifest["guard_sha256"] = hashlib.sha256(reloc_guard).hexdigest()
        consts["NT01_GUARD_RELOCATE_FDT"] = 1

    kernel_bytes = bytes(kernel_blob)
    dtb_path = capture_dir / "active.dtb"
    dtb_blob = dtb_path.read_bytes()
    v2_hdr = build_v2_header(kernel_bytes, dtb_blob, os_version=args.os_version)
    v2_img = v2_hdr + pad_page(kernel_bytes) + pad_page(dtb_blob)
    wrapped_img.write_bytes(v2_img)

    guard_manifest["artifact_sha256"] = hashlib.sha256(v2_img).hexdigest()
    guard_manifest["artifact_bytes"] = len(v2_img)
    guard_manifest["boot_header_version"] = 2
    guard_manifest["dtb_bytes"] = len(dtb_blob)
    guard_manifest["dtb_addr"] = "0xb740b000"
    gm_path.write_text(json.dumps(guard_manifest, indent=2) + "\n", encoding="utf-8")

    print(
        f"PACK_V2_OK tag={tag} img={wrapped_img} ({len(v2_img)} bytes) "
        f"kernel={len(kernel_bytes)} dtb={len(dtb_blob)} os_version={hex(args.os_version)} "
        f"relocate_fdt={args.relocate_fdt} guard_bytes={guard_manifest['guard_bytes']}"
    )
    print(f"WDT_BARK_MS={consts['WDT_BARK_MS']} WDT_BITE_MS={consts['WDT_BITE_MS']} (verify-guard-split PASS)")


if __name__ == "__main__":
    main()
