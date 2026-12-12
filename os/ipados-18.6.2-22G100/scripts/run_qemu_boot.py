#!/usr/bin/env python3
"""Boot an xnu-11417 kernel Mach-O in QEMU aarch64 using DarwinBoot + AAVMF."""
import argparse
import shutil
import subprocess
from pathlib import Path

UNIXNU_ROOT = Path("../nt01-unixnu/UniXNU")
DIAG_BOOT = Path("../nt01-tools/UniXNU-reference/package/Build/Out/AARCH64-DEBUG/UniXNU.efi")
DARWINBOOT = Path("../nt01-tools/UniXNU-reference/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi")
MAKE_DT = UNIXNU_ROOT / "scripts/qemu-entry/make-dt.py"
AAVMF_CODE = Path("/usr/share/AAVMF/AAVMF_CODE.fd")
AAVMF_VARS = Path("/usr/share/AAVMF/AAVMF_VARS.fd")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--timeout", type=int, default=45)
    p.add_argument("--extra-args", default="")
    p.add_argument("--trust-cache", type=Path)
    p.add_argument("--armdt", action="store_true", help="Pass --platform-compatible xiaomi,sheng instead of pure --armvirt")
    p.add_argument("--disk", type=Path, help="Optional extra read-only raw block image attached as virtio-blk-device")
    args = p.parse_args()

    out = args.output.resolve()
    esp = out / "esp"
    payloads = esp / "EFI/UniXNU/Payloads"
    payloads.mkdir(parents=True, exist_ok=True)
    (esp / "EFI/BOOT").mkdir(parents=True, exist_ok=True)

    shutil.copyfile(DIAG_BOOT, esp / "EFI/BOOT/BOOTAA64.EFI")
    shutil.copyfile(DARWINBOOT, payloads / "DarwinBoot.efi")
    shutil.copyfile(args.kernel, payloads / "kernel.macho")

    trust_sidecar = payloads / "kernel.macho.trustcache"
    if args.trust_cache:
        shutil.copyfile(args.trust_cache, trust_sidecar)
    else:
        trust_sidecar.unlink(missing_ok=True)

    adt = payloads / "kernel.macho.adt"
    dt_cmd = [
        "python3", str(MAKE_DT),
        "--output", str(adt),
        "--dram-size", str(2048 * 1024 * 1024),
        "--qemu-accel", "tcg",
        "--armvirt",
        "--armcpu",
    ]
    if args.armdt:
        dt_cmd.extend(["--platform-compatible", "xiaomi,sheng"])
    if args.trust_cache:
        dt_cmd.append("--trust-cache")
    subprocess.run(dt_cmd, check=True)

    kargs = f"-v serial=3 debug=0x14e kt_fixed_zones=120 sched_preemption_disable_debug_mode=0 interrupt_masked_debug_mode=0 {args.extra_args}".strip()
    (esp / "EFI/UniXNU/unixnu.toml").write_text(
        f'''version = 1
[boot]
timeout = 1
default = "ipados18"
[kits]
autoload = false
[[driver]]
path = "Payloads/DarwinBoot.efi"
[[entry]]
id = "ipados18"
title = "iPadOS 18.6.2 (22G100) xnu-11417"
type = "xnu"
path = "Payloads/kernel.macho"
args = "{kargs}"
'''
    )

    vars_fd = out / "vars.fd"
    shutil.copyfile(AAVMF_VARS, vars_fd)
    uart_log = out / "uart.log"
    uart_log.unlink(missing_ok=True)

    cmd = [
        "timeout", str(args.timeout),
        "qemu-system-aarch64",
        "-M", "virt,virtualization=off,secure=off,gic-version=3",
        "-accel", "tcg",
        "-cpu", "cortex-a710",
        "-m", "2048",
        "-smp", "1",
        "-device", "ramfb",
        "-display", "none",
        "-monitor", "none",
        "-nic", "none",
        "-no-reboot",
        "-serial", f"file:{uart_log}",
        "-drive", f"if=pflash,format=raw,readonly=on,file={AAVMF_CODE}",
        "-drive", f"if=pflash,format=raw,file={vars_fd}",
        "-drive", f"if=none,id=esp,format=raw,readonly=on,file=fat:{esp}",
        "-device", "virtio-blk-pci,drive=esp",
    ]
    if args.disk:
        cmd.extend([
            "-global", "virtio-mmio.force-legacy=false",
            "-drive", f"if=none,id=disk0,format=raw,readonly=on,file={args.disk.resolve()}",
            "-device", "virtio-blk-device,drive=disk0",
        ])

    res = subprocess.run(cmd)
    print(f"QEMU exited with code {res.returncode} (124=timeout reached); uart.log bytes={uart_log.stat().st_size if uart_log.exists() else 0}")


if __name__ == "__main__":
    main()
