#!/usr/bin/env python3
"""Pack iPadOS 18 (22G100) kernel, ADT, root policies, data seed, and Guard UEFI into boot image."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

KIT_ROOT = Path("../nt01-kit")
sys.path.insert(0, str(KIT_ROOT))

from kit.adt import inspect_adt_bytes  # noqa: E402
from kit.store import materialize_blobs, verify_manifest  # noqa: E402

ROOT = Path(".")
DEFAULT_BOOT_ARGS = (
    "debug=0x14e uefi-watchdog=1 autoreset=180 pmgr=2 use_contiguous_hint=0 "
    "kt_fixed_zones=120 -no_slto_panic smp=1 armcpu-spi-ipi=1 armcpu-self-ipi=1 "
    "armcpu-edge=1 timebase-hz=24000000 native-source-storage=1 native-ufs-root=1 "
    "storage-probe=1 qcom-usb-debug=1 qcom-usb-ctl=1 -enable_kprintf_spam "
    "data-persist=2 data-reset=1 disable-watchdogd=1 lite=1 log=1 vc-text=1 "
    "gpu-addon=0 -v serial=3"
)


def run_checked(cmd: list[str], *, env: dict[str, str] | None = None, log_file: Path | None = None) -> str:
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if log_file is not None:
        log_file.write_text((proc.stdout or "") + (proc.stderr or ""), encoding="utf-8")
    if proc.returncode != 0:
        raise SystemExit(f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{(proc.stderr or proc.stdout).strip()}")
    return proc.stdout


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=ROOT / "hw/pack")
    ap.add_argument("--boot-args", default=DEFAULT_BOOT_ARGS)
    ap.add_argument("--tag", default=None)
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

    kernel_macho = ROOT / "hw/build/kernel.macho"
    trustcache = ROOT / "ipsw/22G100/trustcache.bundle"
    vroot = ROOT / "hw/inputs/root-policies.bin"
    initrd = ROOT / "hw/inputs/data-22G100.dbr"
    for p in (kernel_macho, trustcache, vroot, initrd):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")

    # 1. Materialize & patch ADT from desktop-common manifest
    adt_manifest = verify_manifest(KIT_ROOT, "manifest:adt/audio-mic-fix-adt-v1", "adt")
    fw_manifest = verify_manifest(KIT_ROOT, "manifest:firmware/qcom-usblink-r35-83d5588", "firmware")

    with tempfile.TemporaryDirectory(prefix="p18-adt-") as td:
        tmp = Path(td)
        adt_src = materialize_blobs(KIT_ROOT, adt_manifest, tmp)["kernel.macho.adt"].read_bytes()

    old_uuid = b"2F8E6EED-68D5-4261-B8A3-12571BAA2DD4"
    new_uuid = b"CD7FC850-B3EC-4738-983F-1631D0CF88B4"
    if adt_src.count(old_uuid) != 1:
        raise SystemExit(f"Expected 1 occurrence of {old_uuid!r} in ADT, got {adt_src.count(old_uuid)}")
    adt_patched = adt_src.replace(old_uuid, new_uuid, 1)
    adt_info = inspect_adt_bytes(adt_patched)
    print(f"[adt] xnu_window_mib={adt_info['xnu_window_mib']}, required={adt_info['required_all']}")

    # 2. Populate payload directory
    shutil.copy2(kernel_macho, payload_dir / "kernel.macho")
    (payload_dir / "kernel.macho.adt").write_bytes(adt_patched)
    shutil.copy2(trustcache, payload_dir / "kernel.macho.trustcache")
    shutil.copy2(vroot, payload_dir / "kernel.macho.vroot")
    shutil.copy2(initrd, payload_dir / "kernel.macho.initrd")
    (payload_dir / "kernel.macho.gpuaddon").write_bytes(b"\x00" * 4096)

    if len(args.boot_args.encode("ascii")) >= 1024:
        raise SystemExit(f"boot-args too long ({len(args.boot_args)} bytes)")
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
        'title = "qvanise iPadOS 18.6.2 (22G100) Phase 3A"\n'
        'type = "xnu"\n'
        'path = "Payloads/kernel.macho"\n'
        f'args = "{args.boot_args}"\n'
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

    guard_manifest = json.loads((wrapped_dir / "guard-manifest.json").read_text(encoding="utf-8"))
    consts = guard_manifest.get("constants", {})
    if consts.get("WDT_BARK_MS") != 30000 or consts.get("WDT_BITE_MS") != 45000:
        raise SystemExit(
            f"SAFETY VIOLATION: Guard WDT constants mismatch: "
            f"WDT_BARK_MS={consts.get('WDT_BARK_MS')}, WDT_BITE_MS={consts.get('WDT_BITE_MS')}"
        )

    print(f"PACK_OK tag={tag} img={wrapped_img} ({wrapped_img.stat().st_size} bytes)")
    print(f"WDT_BARK_MS={consts['WDT_BARK_MS']} WDT_BITE_MS={consts['WDT_BITE_MS']} (verify-guard-split PASS)")


if __name__ == "__main__":
    main()
