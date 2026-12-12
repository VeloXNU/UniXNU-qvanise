#!/usr/bin/env python3
"""Build a symbol-bearing xnu-11417.140.69 RELEASE reference kernel in an isolated tree on Mac."""
import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
from pathlib import Path


def file_hash(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def linked_objects(directory: Path, lto: bool):
    if lto:
        objects = (directory / "nonltolink.filelist").read_text().splitlines()
        generated = directory / "justlto.o"
        objects += [str(p) for p in sorted(generated.glob("*.o"))] if generated.is_dir() else [str(generated)]
    else:
        objects = (directory / "link.filelist").read_text().splitlines()
        objects += [
            str(directory / name)
            for name in ("version.o", "lastkerneldataconst.o", "lastkernelconstructor.o")
            if (directory / name).is_file()
        ]
    return [str(Path(name) if Path(name).is_absolute() else directory / name) for name in objects if name.strip()]


def require_link_phase(directory: Path, lto: bool, returncode: int, build_log: str, log_path: Path):
    errors = re.findall(r"^.*:\d+:\d+: (?:fatal )?error:.*$", build_log, re.M)
    filelist = directory / ("nonltolink.filelist" if lto else "link.filelist")
    if errors or not filelist.is_file():
        detail = "\n".join(errors[:8]) or f"Link input list not generated: {filelist}"
        raise SystemExit(f"RELEASE reference compilation failed ({returncode}); log {log_path}\n{detail}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--root", type=Path, default=Path("/Volumes/data/nt01-ipados18"))
    p.add_argument("--lto", action="store_true")
    opts = p.parse_args()

    mode = "lto" if opts.lto else "snapshot"
    root = opts.root.resolve()
    build_root = root / "build/xnu/fileset-reference"
    final = build_root / "mach.release.bcm2837.unstripped.noctf"
    cache_record = final.with_suffix(".json")
    sdk = root / ".cache/fakeroot"

    archives = [root / "build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a"]
    forced = [
        root / "build/armvirt-platform/libArmVirtPlatform.a",
        root / "build/armcpu/libArmCpu.a",
        root / "build/libpthread-kernel/libpthread_kernel.a",
    ]
    for a in archives + forced:
        if not a.is_file():
            raise SystemExit(f"Missing required archive: {a}")

    inputs = {
        "mode": mode,
        "target": "ios",
        "ios_version": "18.0",
        "darwin": "24.6.0",
        "xnu_version": "11417.140.69",
        "script": file_hash(Path(__file__)),
        "archives": {str(a.relative_to(root)): file_hash(a) for a in archives + forced},
    }
    if cache_record.is_file() and final.is_file():
        try:
            saved = json.loads(cache_record.read_text())
            if saved.get("inputs") == inputs and saved.get("sha256") == file_hash(final):
                print(f"RELEASE reference cache hit ({mode}): {final}")
                return
        except Exception:
            pass

    output = build_root / f"{mode}-11417"
    output.mkdir(parents=True, exist_ok=True)
    source = output / "source"
    if not source.exists():
        shutil.copytree(root / ".cache/xnu-work", source, symlinks=True, ignore=shutil.ignore_patterns(".git"))
        sleh = source / "osfmk/arm64/sleh.c"
        text = sleh.read_text()
        misplaced = "\n\tboot_progress_user_breakpoint(state, esr);\n#if __has_feature(ptrauth_calls)"
        if misplaced in text:
            sleh.write_text(text.replace(misplaced, "\n#if __has_feature(ptrauth_calls)", 1))

    owner_hdr = root / "build/xnu/owner-data-volume.h"
    vm_unsafe = "-DVM_UNSAFE_TYPES" if "FORCE_UNSAFE_TYPES" in (source / "bsd/conf/Makefile.template").read_text() else ""
    jobs = os.cpu_count() or 8

    env = dict(
        os.environ,
        KERNEL_SDKROOT=str(sdk),
        XNU_AVAILABILITY_PL=str(sdk / "usr/local/libexec/availability.pl"),
        PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:" + os.environ.get("PATH", ""),
    )
    flags = (
        "-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers "
        "-Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override "
        "-Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 -DXNU_SOURCE_CORECRYPTO14=1 -DXNU_BOOT_PROGRESS=0"
    )
    extra_archives = " ".join(
        [f"-L{sdk}/usr/local/lib/kernel", "-lfirehose_kernel", *map(str, archives), *(f"-Wl,-force_load,{p}" for p in forced)]
    )
    args = [
        "make", "-C", str(source), "build",
        "SDKROOT=iphoneos", "ARCH_CONFIGS=ARM64", "MACHINE_CONFIGS=BCM2837", "KERNEL_CONFIGS=RELEASE",
        "ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e",
        "LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY",
        "ARM64_LINK_ADDR=0xfffffff007004000", "ARM64_PLKSEG_ADDR=0xfffffff004004000",
        "DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=18.0 -DXNU_TARGET_OS_IOS",
        "DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,18.0",
        "RC_DARWIN_KERNEL_VERSION=24.6.0", "RC_ProjectSourceVersion=11417.140.69",
        f"BUILD_LTO={int(opts.lto)}", "BOUND_CHECKS=0", "BUILD_WERROR=0", f"MAKEJOBS=-j{jobs}",
        "LDFLAGS_KERNEL_LTO=-miphoneos-version-min=18.0 -Wl,-mllvm,-inline-threshold=100",
        f"CFLAGS_EXTRA={flags}",
        "XNU_KERNEL_CHAINED_FIXUPS=1",
        "KernelConfigTables.cpo_CFLAGS_ADD=",
        "startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=1",
        "vfs_conf.o_CFLAGS_ADD=-DMOCKFS=0",
        "ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE=0",
        "bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR=0 -DXNU_VERIFIED_ROOT_PROBE=0 -DXNU_OWNER_ROOT_AUDIT=0 "
        "-DXNU_OWNER_ROOT_TRUST=0 -DXNU_ADRENO_FIRMWARE_PROBE=0 -DXNU_ADRENO_PM4_PROBE=0 -DXNU_SMMU4K_PROBE=0 "
        "-DXNU_CONSTANT_UPLOADS_PROBE=0 -DXNU_NATIVE_LEGACY_DISPLAY=0 -DXNU_NATIVE_OFFLINE_GPU=0",
        "IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY=0 -DXNU_NATIVE_LEGACY_DISPLAY=0",
        "IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST=0",
        f"kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT=0 -DXNU_OWNER_CACHE_MOUNT=0 -DXNU_OWNER_CACHE_STARTUP=0 "
        f"-DXNU_OWNER_BOOT_MANIFEST=0 -DXNU_OWNER_DATA_MOUNT=0 -DXNU_NATIVE_RAM_BLOCK=0 "
        f"-DXNU_OWNER_CRYPTEX_FILES=0 -DXNU_OWNER_UNION_SYSTEMOS=0 -include {owner_hdr}",
        f"vm_unix.o_CFLAGS_ADD={vm_unsafe} -DXNU_OWNER_CACHE_CARRIER=0 -DXNU_OWNER_CACHE_CARRIER_WRONG_UUID=0",
        "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=0",
        "zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE=0",
        "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1",
        "copyio.o_CFLAGS_ADD=-march=armv8.1-a",
        "pcb.o_CFLAGS_ADD=-march=armv8.1-a",
        "platform_tests.o_CFLAGS_ADD=-march=armv8.1-a",
        f"LD_KERNEL_ARCHIVES={extra_archives}",
        "XNU_EXTERNAL_KERNEL_ARCHIVES=" + " ".join(map(str, archives + forced)),
        f"OBJROOT={output}/{mode}-obj",
        f"SYMROOT={output}/{mode}-sym",
        f"DSTROOT={output}/{mode}-dst",
    ]
    log_path = output / f"{mode}-build.log"
    with log_path.open("w") as log:
        result = subprocess.run(args, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
    print("RELEASE reference pass1 exit", result.returncode, "log", log_path, flush=True)

    obj_dir = output / f"{mode}-obj/RELEASE_ARM64_BCM2837"
    build_log = log_path.read_text()
    require_link_phase(obj_dir, opts.lto, result.returncode, build_log, log_path)

    stub_names = sorted(
        set(re.findall(r'^\s+"(_(?:native_[a-z0-9_]+|boot_log_[a-z0-9_]+|boot_cache_input_capture))"', build_log, re.M))
    )
    if stub_names:
        (output / "native-stubs.c").write_text("".join(f"long {name[1:]};\n" for name in stub_names))
        iphoneos = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
        subprocess.run(
            ["xcrun", "clang", "-arch", "arm64e", "-mkernel", "-isysroot", iphoneos, "-c",
             "-o", str(output / "native-stubs.o"), str(output / "native-stubs.c")],
            check=True,
        )
        at = next(i for i, a in enumerate(args) if a.startswith("LD_KERNEL_ARCHIVES="))
        args[at] += f" -Wl,-force_load,{output}/native-stubs.o"

    objects = linked_objects(obj_dir, opts.lto) + list(map(str, archives + forced))
    names = set()
    for i in range(0, len(objects), 100):
        listed = subprocess.run(["xcrun", "nm", "-gUj", *objects[i:i + 100]], capture_output=True, text=True, check=True)
        names.update(sym for sym in listed.stdout.splitlines() if sym.startswith("_") and " " not in sym)

    removed = []
    for path in sorted((source / "config").glob("*.exports")):
        lines = path.read_text().splitlines(keepends=True)
        rejected = {
            line.strip()
            for line in lines
            if line.strip().startswith("_") and ":" not in line
            and not any(fnmatch.fnmatchcase(n, line.strip()) for n in names)
        }
        if rejected:
            removed.extend(sorted(rejected))
            path.write_text("".join(line for line in lines if line.strip() not in rejected))

    # Clear cached kpi/symbolset exports so pass2 regenerates them without unavailable symbols
    for stale in (obj_dir / "all-kpi.exp", obj_dir / "symbolsets.plist"):
        if stale.exists():
            stale.unlink()
    if (obj_dir / "config").is_dir():
        shutil.rmtree(obj_dir / "config", ignore_errors=True)

    print("removed", len(removed), "unavailable forced exports; linking pass2", flush=True)
    with log_path.open("a") as log:
        result = subprocess.run(args, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
    print("RELEASE reference pass2 exit", result.returncode, flush=True)
    if result.returncode != 0:
        raise SystemExit(result.returncode)

    built = obj_dir / "mach.release.bcm2837.unstripped"
    built_noctf = obj_dir / "mach.release.bcm2837.unstripped.noctf"
    chosen = built_noctf if built_noctf.is_file() else built
    tmp = final.with_suffix(".tmp")
    shutil.copyfile(chosen, tmp)
    os.replace(tmp, final)
    cache_record.write_text(json.dumps({"inputs": inputs, "sha256": file_hash(final), "build": str(output)}, indent=2) + "\n")
    print("RELEASE reference ready:", final, flush=True)


if __name__ == "__main__":
    main()
