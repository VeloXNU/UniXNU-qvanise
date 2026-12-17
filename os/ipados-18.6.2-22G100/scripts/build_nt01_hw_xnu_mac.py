#!/usr/bin/env python3
"""Build and link the Phase 3 NT01 hardware xnu-11417 kernel on Mac."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys

ROOT = Path(os.environ.get("NT01_IPADOS18_MAC_ROOT", "/Volumes/data/nt01-ipados18"))
XNU_SRC = ROOT / "hw/xnu-11417-nt01"
HW_BUILD = ROOT / "hw/build"
XNU_OBJ = HW_BUILD / "xnu-obj"
XNU_SYM = HW_BUILD / "xnu-sym"
XNU_DST = HW_BUILD / "xnu-dst"
OBJ_DIR = XNU_OBJ / "DEVELOPMENT_ARM64_BCM2837"
DRV_BUILD = HW_BUILD / "drivers"
RELINK = HW_BUILD / "relink"

SRC_ROOT = ROOT / "hw/src"
INPUTS_DIR = ROOT / "hw/inputs"
KIT_STORAGE = Path(
    "/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/"
    "smp8-telemetry-kimi/stage/out/qvanise/ipados-27.0.1-24A446/qvanise/"
    "tree/build/sheng-source-storage"
)
QUD_DIR = Path("/Volumes/data/m2a/int-120hz-v2-kernel-build/relink/qud")
KIT_SRC = Path("/Volumes/data/nt01-kit/src/kernel")
KIMI_STAGE = Path("/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/smp8-telemetry-kimi/stage")
KIMI_CORE = KIMI_STAGE / "core"
KIMI_TREE = KIMI_STAGE / "out/qvanise/ipados-27.0.1-24A446/qvanise/tree"
ABI_DIR = ROOT / "hw/phase3b/abi"
LLVM_OBJCOPY = "/opt/homebrew/opt/llvm/bin/llvm-objcopy"
SDKROOT_IOS = "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk"


def load_cmd_json(path: Path) -> dict:
    return json.loads(path.read_text().strip().rstrip(","))


def build_compile_cmd(
    record: dict,
    src: Path,
    out: Path,
    includes: list[str],
    extra: list[str],
    opt: str = "-Oz",
) -> list[str]:
    args = record["arguments"]
    cmd = [args[0], *includes]
    i = 1
    replaced = False
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            cmd.append(str(src))
            replaced = True
        elif val == "-o":
            cmd.extend(["-o", str(out)])
            i += 1
        elif val in ("-MF", "-MT", "-MQ", "-MJ", "-serialize-diagnostics"):
            i += 1
        elif val in ("-MD", "-MMD", "-MP"):
            pass
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif val in ("-O2", "-O0", "-Os", "-Oz"):
            cmd.append(opt)
        elif not val.startswith("-W"):
            cmd.append(val)
        i += 1
    if not replaced:
        raise SystemExit(f"Compile DB record {record.get('file')} missing source path")
    cmd += ["-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-error", "-mgeneral-regs-only"]
    if src.suffix != ".c":
        cmd += [
            "-Wno-c99-designator",
            "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-Wno-unnecessary-virtual-specifier",
        ]
    cmd += [*extra, "-MD", "-MF", str(out.with_suffix(".d"))]
    return cmd


def compile_one(
    record: dict,
    src: Path,
    out: Path,
    includes: list[str],
    extra: list[str],
    env: dict[str, str],
    opt: str = "-Oz",
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = build_compile_cmd(record, src, out, includes, extra, opt=opt)
    res = subprocess.run(cmd, cwd=record["directory"], env=env, capture_output=True, text=True)
    (out.with_suffix(".log")).write_text(res.stdout + res.stderr)
    if res.returncode != 0:
        print(f"FAILED compiling {src}:\n{(res.stdout + res.stderr)[-4000:]}")
        raise SystemExit(1)
    return out


def deferred_driver(obj: Path, initializer_sym: str) -> Path:
    late = obj.with_suffix(".late.o")
    subprocess.run(
        [
            LLVM_OBJCOPY,
            "--remove-section=__DATA,__mod_init_func",
            f"--globalize-symbol=__GLOBAL__sub_I_{initializer_sym}",
            str(obj),
            str(late),
        ],
        check=True,
    )
    return late


def relocate_cstrings(obj: Path, sec_name: str) -> Path:
    raw = obj.with_suffix(".raw.o")
    shutil.move(str(obj), str(raw))
    subprocess.run(
        [
            "xcrun",
            "ld",
            "-r",
            "-arch",
            "arm64e",
            "-rename_section",
            "__TEXT",
            "__cstring",
            "__DATA_CONST",
            sec_name,
            "-o",
            str(obj),
            str(raw),
        ],
        check=True,
    )
    return obj


def archive(out_a: Path, objs: list[Path], env_ar: dict[str, str]) -> Path:
    out_a.parent.mkdir(parents=True, exist_ok=True)
    if out_a.exists():
        out_a.unlink()
    subprocess.run(["xcrun", "ar", "rcs", str(out_a), *[str(o) for o in objs]], env=env_ar, check=True)
    return out_a


def patch_armcpu_source(src: Path, dst: Path) -> Path:
    dst.parent.mkdir(parents=True, exist_ok=True)
    txt = src.read_text()
    spi_cfg_target = (
        "static void spiIpiConfigure (uintptr_t dist, uint32_t core, uint64_t aff)\n"
        "{\n"
        "  const uint32_t id = kIpiSpiBase + core;\n"
        "  write32 (dist, 0x80 + (id / 32) * 4, read32 (dist, 0x80 + (id / 32) * 4) | (1U << (id % 32)));\n"
        "  write32 (dist, 0xc00 + (id / 16) * 4, read32 (dist, 0xc00 + (id / 16) * 4) | (2U << ((id % 16) * 2)));\n"
        "  write32 (dist, 0x400 + (id / 4) * 4, 0x80808080);\n"
        "  write64 (dist, 0x6000 + 8 * id, aff & 0xff00ffffffULL);\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  write32 (dist, 0x100 + (id / 32) * 4, 1U << (id % 32));\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "}"
    )
    spi_cfg_repl = (
        "static volatile uint32_t gSpiIpiLock = 0;\n"
        "static void spiIpiConfigure (uintptr_t dist, uint32_t core, uint64_t aff)\n"
        "{\n"
        "  const uint32_t id = kIpiSpiBase + core;\n"
        "  while (__atomic_exchange_n (&gSpiIpiLock, 1U, __ATOMIC_ACQUIRE) != 0U) {\n"
        "    __asm__ volatile (\"yield\" ::: \"memory\");\n"
        "  }\n"
        "  write32 (dist, 0x80 + (id / 32) * 4, read32 (dist, 0x80 + (id / 32) * 4) | (1U << (id % 32)));\n"
        "  write32 (dist, 0xc00 + (id / 16) * 4, read32 (dist, 0xc00 + (id / 16) * 4) | (2U << ((id % 16) * 2)));\n"
        "  write32 (dist, 0x400 + (id / 4) * 4, 0x80808080);\n"
        "  write64 (dist, 0x6000 + 8 * id, aff & 0xff00ffffffULL);\n"
        "  write32 (dist, 0x280 + (id / 32) * 4, 1U << (id % 32));\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  write32 (dist, 0x100 + (id / 32) * 4, 1U << (id % 32));\n"
        "  __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  __atomic_store_n (&gSpiIpiLock, 0U, __ATOMIC_RELEASE);\n"
        "}"
    )
    if txt.count(spi_cfg_target) != 1:
        raise SystemExit(f"Unexpected ArmCpu spiIpiConfigure count: {txt.count(spi_cfg_target)}")
    txt = txt.replace(spi_cfg_target, spi_cfg_repl, 1)

    init_dist_target = (
        "  for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {\n"
        "    write32 (dist, 0x180 + id / 8, 0xffffffff);\n"
        "  }\n"
        "  return true;\n"
        "}"
    )
    init_dist_repl = (
        "  for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {\n"
        "    write32 (dist, 0x180 + id / 8, 0xffffffff);\n"
        "  }\n"
        "  if (gSpiIpi) {\n"
        "    write32 (dist, 0x80 + (kIpiSpiBase / 32) * 4, read32 (dist, 0x80 + (kIpiSpiBase / 32) * 4) | (0xffU << (kIpiSpiBase % 32)));\n"
        "    write32 (dist, 0xc00 + (kIpiSpiBase / 16) * 4, read32 (dist, 0xc00 + (kIpiSpiBase / 16) * 4) | 0x0000aaaaU);\n"
        "    write32 (dist, 0x280 + (kIpiSpiBase / 32) * 4, 0xffU << (kIpiSpiBase % 32));\n"
        "    __asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
        "  }\n"
        "  return true;\n"
        "}"
    )
    if txt.count(init_dist_target) != 1:
        raise SystemExit(f"Unexpected ArmCpu initDistributor count: {txt.count(init_dist_target)}")
    dst.write_text(txt.replace(init_dist_target, init_dist_repl, 1))
    return dst


def run_stage1_xnu_make(clean: bool) -> None:
    print("=== [Stage 1/3] Compiling hw/xnu-11417-nt01 objects ===")
    if clean and XNU_OBJ.exists():
        shutil.rmtree(XNU_OBJ)
    for d in (XNU_OBJ, XNU_SYM, XNU_DST):
        d.mkdir(parents=True, exist_ok=True)
    if not clean:
        for rel in (
            "iokit/DEVELOPMENT/KernelConfigTables.cpo",
            "bsd/DEVELOPMENT/bsd_init.o",
            "iokit/DEVELOPMENT/IOUserClient.cpo",
            "osfmk/DEVELOPMENT/pmap.o",
        ):
            p = OBJ_DIR / rel
            if p.exists():
                p.unlink()

    jobs = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
    sdkroot = str(ROOT / ".cache/fakeroot")
    crypto_a = ROOT / "build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a"
    armdt_a = ROOT / "build/armdt-platform/libArmDTPlatform.a"
    armcpu_a = ROOT / "build/armcpu/libArmCpu.a"
    pthread_a = ROOT / "build/libpthread-kernel/libpthread_kernel.a"
    for f in (crypto_a, armdt_a, armcpu_a, pthread_a):
        if not f.is_file():
            raise SystemExit(f"Missing prebuilt base archive: {f}")

    extra_cflags = (
        "-Wno-reserved-identifier -Wno-pre-c11-compat "
        "-Wno-missing-designated-field-initializers -Wno-suggest-override "
        "-Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override "
        "-Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 "
        "-DXNU_SOURCE_CORECRYPTO14=1 -DXNU_BOOT_PROGRESS=0 "
        "-DXNU_QCOM_USB_DEBUG=1 "
        "-I/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/nt01-qud-desktop/qud/include"
    )
    vm_unix_types = "-DVM_UNSAFE_TYPES" if "FORCE_UNSAFE_TYPES" in (XNU_SRC / "bsd/conf/Makefile.template").read_text() else ""
    owner_hdr = INPUTS_DIR / "owner-data-volume.h"

    ld_archives = (
        f"-L{sdkroot}/usr/local/lib/kernel -lfirehose_kernel {crypto_a} "
        f"-Wl,-force_load,{armdt_a} -Wl,-force_load,{armcpu_a} -Wl,-force_load,{pthread_a}"
    )
    ext_deps = f"{crypto_a} {armdt_a} {armcpu_a} {pthread_a}"

    env = dict(
        os.environ,
        KERNEL_SDKROOT=sdkroot,
        XNU_AVAILABILITY_PL=f"{sdkroot}/usr/local/libexec/availability.pl",
        PATH=f"/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:{os.environ.get('PATH', '')}",
        ZERO_AR_DATE="1",
    )

    make_cmd = [
        "make", "-C", str(XNU_SRC), "build",
        "XCRUN=/usr/bin/xcrun",
        "SDKROOT=iphoneos",
        "ARCH_CONFIGS=ARM64",
        "MACHINE_CONFIGS=BCM2837",
        "KERNEL_CONFIGS=DEVELOPMENT",
        "CFLAGS_DEVELOPMENTARM64=-Os",
        "UBSAN_MINIMAL_RUNTIME=",
        "ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e",
        "LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY",
        "ARM64_LINK_ADDR=0xfffffff007004000",
        "ARM64_PLKSEG_ADDR=0xfffffff004004000",
        "DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=18.0 -DXNU_TARGET_OS_IOS",
        "DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,18.0",
        "RC_DARWIN_KERNEL_VERSION=24.6.0",
        "RC_ProjectSourceVersion=11417.140.69",
        "BUILD_LTO=0",
        "BOUND_CHECKS=0",
        "BUILD_WERROR=0",
        "BUILD_JSON_COMPILATION_DATABASE=1",
        f"MAKEJOBS=-j{jobs}",
        f"CFLAGS_EXTRA={extra_cflags}",
        "XNU_KERNEL_CHAINED_FIXUPS=1",
        "KernelConfigTables.cpo_CFLAGS_ADD=-DXNU_NATIVE_AES=0 -DXNU_NATIVE_RAM_BLOCK=0",
        "startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=1",
        "vfs_conf.o_CFLAGS_ADD=-DMOCKFS=0",
        "ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE=1 -O2",
        "bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR=1 -DXNU_VERIFIED_ROOT_PROBE=0 -DXNU_OWNER_ROOT_AUDIT=1 -DXNU_OWNER_ROOT_TRUST=1 -DXNU_ADRENO_FIRMWARE_PROBE=0 -DXNU_ADRENO_PM4_PROBE=0 -DXNU_SMMU4K_PROBE=0 -DXNU_CONSTANT_UPLOADS_PROBE=0 -DXNU_NATIVE_LEGACY_DISPLAY=1 -DXNU_NATIVE_OFFLINE_GPU=1",
        "IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY=1 -DXNU_NATIVE_LEGACY_DISPLAY=1 -O2",
        "IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST=1",
        f"kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT=0 -DXNU_OWNER_CACHE_MOUNT=1 -DXNU_OWNER_CACHE_STARTUP=1 -DXNU_OWNER_BOOT_MANIFEST=1 -DXNU_OWNER_DATA_MOUNT=1 -DXNU_NATIVE_RAM_BLOCK=1 -DXNU_OWNER_CRYPTEX_FILES=0 -DXNU_OWNER_UNION_SYSTEMOS=1 -include {owner_hdr}",
        f"vm_unix.o_CFLAGS_ADD={vm_unix_types} -DXNU_OWNER_CACHE_CARRIER=0 -DXNU_OWNER_CACHE_CARRIER_WRONG_UUID=0",
        "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=1",
        "zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE=0 -O2",
        "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1 -DXNU_QCOM_USB_DEBUG=1",
        f"vm_fault.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_map.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_resident.o_CFLAGS_ADD={vm_unix_types} -O2",
        "pmap.o_CFLAGS_ADD=-O2",
        "sched_prim.o_CFLAGS_ADD=-O2",
        "sched_clutch.o_CFLAGS_ADD=-O2",
        "ipc_kmsg.o_CFLAGS_ADD=-O2",
        "ipc_mqueue.o_CFLAGS_ADD=-O2",
        "ipc_port.o_CFLAGS_ADD=-O2",
        "ipc_right.o_CFLAGS_ADD=-O2",
        "mach_msg.o_CFLAGS_ADD=-O2",
        "sleh.o_CFLAGS_ADD=-O2",
        "kalloc.o_CFLAGS_ADD=-O2",
        "lck_spin.o_CFLAGS_ADD=-O2",
        "locks_arm.o_CFLAGS_ADD=-O2",
        "machine_routines_common.o_CFLAGS_ADD=-O2",
        "preemption_disable.o_CFLAGS_ADD=-O2",
        "locks.o_CFLAGS_ADD=-O2",
        "task.o_CFLAGS_ADD=-O2",
        "ast.o_CFLAGS_ADD=-O2",
        "clock.o_CFLAGS_ADD=-O2",
        "timer_call.o_CFLAGS_ADD=-O2",
        "machine_routines.o_CFLAGS_ADD=-O2",
        "cpu.o_CFLAGS_ADD=-O2",
        "rtclock.o_CFLAGS_ADD=-O2",
        "kern_event.o_CFLAGS_ADD=-O2",
        "kern_descrip.o_CFLAGS_ADD=-O2",
        f"kern_mman.o_CFLAGS_ADD={vm_unix_types} -O2",
        "uipc_usrreq.o_CFLAGS_ADD=-O2",
        "uipc_socket.o_CFLAGS_ADD=-O2",
        "uipc_mbuf.o_CFLAGS_ADD=-O2",
        "OSObject.cpo_CFLAGS_ADD=-O2",
        "OSDictionary.cpo_CFLAGS_ADD=-O2",
        "OSArray.cpo_CFLAGS_ADD=-O2",
        "copyio.o_CFLAGS_ADD=-march=armv8.1-a -O2",
        f"vm_object.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_kern.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_user.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_pageout.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_compressor.o_CFLAGS_ADD={vm_unix_types} -O2",
        f"vm_compressor_pager.o_CFLAGS_ADD={vm_unix_types} -O2",
        "pmap_data.o_CFLAGS_ADD=-O2",
        "thread.o_CFLAGS_ADD=-O2",
        "thread_act.o_CFLAGS_ADD=-O2",
        "waitq.o_CFLAGS_ADD=-O2",
        "turnstile.o_CFLAGS_ADD=-O2",
        "ipc_object.o_CFLAGS_ADD=-O2",
        "ipc_space.o_CFLAGS_ADD=-O2",
        "ipc_voucher.o_CFLAGS_ADD=-O2",
        "ipc_kobject.o_CFLAGS_ADD=-O2",
        "vfs_subr.o_CFLAGS_ADD=-O2",
        "vfs_syscalls.o_CFLAGS_ADD=-O2",
        "kern_synch.o_CFLAGS_ADD=-O2",
        "IOMemoryDescriptor.cpo_CFLAGS_ADD=-O2",
        "IOBufferMemoryDescriptor.cpo_CFLAGS_ADD=-O2",
        "IOWorkLoop.cpo_CFLAGS_ADD=-O2",
        "IOCommandGate.cpo_CFLAGS_ADD=-O2",
        "pcb.o_CFLAGS_ADD=-march=armv8.4-a",
        "platform_tests.o_CFLAGS_ADD=-march=armv8.4-a",
        f"LD_KERNEL_ARCHIVES={ld_archives}",
        f"XNU_EXTERNAL_KERNEL_ARCHIVES={ext_deps}",
        f"OBJROOT={XNU_OBJ}",
        f"SYMROOT={XNU_SYM}",
        f"DSTROOT={XNU_DST}",
    ]
    log_path = HW_BUILD / "xnu-make.log"
    with log_path.open("w") as logf:
        res = subprocess.run(make_cmd, env=env, stdout=logf, stderr=subprocess.STDOUT)

    required = [
        OBJ_DIR / ".LDFLAGS",
        OBJ_DIR / "link.filelist",
        OBJ_DIR / "all-alias.exp",
        OBJ_DIR / "symbolsets.plist",
        OBJ_DIR / "version.o",
        OBJ_DIR / "nonlto.o",
        OBJ_DIR / "lastkerneldataconst.o",
        OBJ_DIR / "lastkernelconstructor.o",
        OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
        OBJ_DIR / "osfmk/DEVELOPMENT/startup.o.json",
        OBJ_DIR / "bsd/DEVELOPMENT/kern_exec.o.json",
    ]
    missing = [str(p) for p in required if not p.is_file()]
    if missing:
        print(f"Stage 1 make failed (rc={res.returncode}), missing {missing}. Log tail:")
        print(log_path.read_text()[-4000:])
        raise SystemExit(1)

    filelist = [l.strip() for l in (OBJ_DIR / "link.filelist").read_text().splitlines() if l.strip()]
    missing_objs = [o for o in filelist if not (OBJ_DIR / o).is_file()]
    if missing_objs:
        print(f"Stage 1 make missing {len(missing_objs)} objects (first 10: {missing_objs[:10]}). Log tail:")
        print(log_path.read_text()[-4000:])
        raise SystemExit(1)
    print(f"Stage 1 OK (make rc={res.returncode}; {len(filelist)} kernel objects compiled with OS_REFCNT_DEBUG=0)")


def run_stage2_and_3() -> None:
    print("=== [Stage 2/3] Compiling Phase 3A NT01 Drivers, Storage, Watchdog & UsbLink ===")
    DRV_BUILD.mkdir(parents=True, exist_ok=True)
    RELINK.mkdir(parents=True, exist_ok=True)
    env_c = dict(os.environ, SDKROOT=SDKROOT_IOS)
    env_ar = dict(os.environ, ZERO_AR_DATE="1")

    cxx_rec = load_cmd_json(OBJ_DIR / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_rec = load_cmd_json(OBJ_DIR / "osfmk/DEVELOPMENT/startup.o.json")
    bsd_rec = load_cmd_json(OBJ_DIR / "bsd/DEVELOPMENT/kern_exec.o.json")

    # 1. libArmDTPlatform.a
    armdt_o = compile_one(
        cxx_rec,
        ROOT / "drivers/ArmDTPlatform/ArmDTPlatform.cpp",
        DRV_BUILD / "ArmDTPlatform.o",
        [f"-I{ROOT / 'drivers/ArmDTPlatform'}"],
        [],
        env_c,
        opt="-Oz",
    )
    lib_armdt = archive(DRV_BUILD / "libArmDTPlatform.a", [armdt_o], env_ar)

    # 2. libArmCpu.a (use newer nt01-kit ArmCpu.cpp with _armcpu_spi_observe + SMP GICD SPI-IPI spinlock fix)
    armcpu_kit_dir = Path(
        "/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/"
        "smp8-telemetry-kimi/stage/out/qvanise/ipados-27.0.1-24A446/qvanise/tree/drivers/ArmCpu"
    )
    armcpu_c = patch_armcpu_source(
        armcpu_kit_dir / "ArmCpu.cpp",
        DRV_BUILD / "armcpu/ArmCpu.cpp",
    )
    armcpu_o = compile_one(
        cxx_rec,
        armcpu_c,
        DRV_BUILD / "ArmCpu.o",
        [f"-I{armcpu_kit_dir}"],
        [],
        env_c,
        opt="-O2",
    )
    lib_armcpu = archive(DRV_BUILD / "libArmCpu.a", [armcpu_o], env_ar)

    # 3. QcomMemorySetup.o
    qms_o = relocate_cstrings(
        compile_one(
            cxx_rec,
            SRC_ROOT / "drivers/QcomMemorySetup/QcomMemorySetup.cpp",
            DRV_BUILD / "QcomMemorySetup.o",
            [f"-I{SRC_ROOT / 'drivers/QcomMemorySetup'}"],
            [],
            env_c,
            opt="-Oz",
        ),
        "__qms_str",
    )

    # 4. Nt01PmgrProvider.o
    pmgr_o = relocate_cstrings(
        compile_one(
            cxx_rec,
            SRC_ROOT / "pmgr/Nt01PmgrProvider.cpp",
            DRV_BUILD / "Nt01PmgrProvider.o",
            [f"-I{SRC_ROOT / 'package'}"],
            [],
            env_c,
            opt="-Oz",
        ),
        "__pmgr_str",
    )

    # 5. Skip eager NativeKeyStoreEvents.o in Phase 3B (compiled deferred in libPhase3bDisplayHidAes.a)
    print("=== [Stage 2B/3] Compiling Phase 3B desktop-gmu.a, libAdreno740.a & Display/HID/AES ===")

    def macho_sections(data: bytes) -> tuple[list[tuple[int, int, int]], list[dict]]:
        magic, cpu, _, _, count = struct.unpack_from("<5I", data)
        if magic != 0xFEEDFACF or cpu != 0x100000C:
            raise SystemExit("Expected 64-bit arm64/arm64e Mach-O object")
        commands, sections, offset = [], [], 32
        for _ in range(count):
            cmd, sz = struct.unpack_from("<2I", data, offset)
            commands.append((cmd, offset, sz))
            if cmd == 0x19:
                nsects = struct.unpack_from("<I", data, offset + 64)[0]
                for idx in range(nsects):
                    at = offset + 72 + 80 * idx
                    va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                    sections.append({
                        "name": data[at:at + 16].rstrip(b"\0").decode(),
                        "va": va,
                        "size": length,
                        "fileoff": fileoff,
                        "command_offset": at,
                    })
            offset += sz
        return commands, sections

    def object_symbols(data: bytes) -> list[tuple[str, int, int]]:
        commands, _ = macho_sections(data)
        st = next(p for c, p, _ in commands if c == 2)
        sy, count, strings, _ = struct.unpack_from("<4I", data, st + 8)
        out_syms = []
        for idx in range(count):
            ix, kind, _, _, va = struct.unpack_from("<IBBHQ", data, sy + idx * 16)
            out_syms.append((data[strings + ix:data.index(b"\0", strings + ix)].decode(), va, kind))
        return out_syms

    def object_vtable(data: bytes, syms: list[tuple[str, int, int]], vt_name: str, count: int) -> list[tuple[str, int] | None]:
        va = next(v for n, v, k in syms if n == vt_name and k != 1)
        _, sections = macho_sections(data)
        entries: dict[int, tuple[str, int]] = {}
        for sec in sections:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for idx in range(rc):
                    off, bits = struct.unpack_from("<2I", data, ro + idx * 8)
                    if (bits >> 27 & 1) and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        entries[sec["va"] + off] = (
                            syms[bits & 0xFFFFFF][0],
                            struct.unpack_from("<Q", data, sec["fileoff"] + off)[0],
                        )
        return [entries.get(va + 16 + i * 8) for i in range(count)]

    def discriminator(name: str) -> int:
        mask = (1 << 64) - 1
        rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
        k0, k1 = struct.unpack("<2Q", bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4]))
        v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

        def rounds(n: int) -> None:
            for _ in range(n):
                v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
                v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
                v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
                v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

        raw = name.encode()
        full = len(raw) & ~7
        for i in range(0, full, 8):
            m = struct.unpack_from("<Q", raw, i)[0]
            v[3] ^= m; rounds(2); v[0] ^= m
        b = (len(raw) << 56) & mask
        for i, ch in enumerate(raw[full:]):
            b |= ch << (8 * i)
        v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xFF; rounds(4)
        return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1

    def emit_abi_binding_objs(
        out_dir: Path,
        prefix: str,
        bindings: dict[str, int],
        data_names: set[str],
        native_aliases: dict[str, str] | None = None,
    ) -> list[Path]:
        out_dir.mkdir(parents=True, exist_ok=True)
        text, addresses = ".text\n.p2align 2\n", ""
        for name, va in sorted(bindings.items()):
            if name in data_names or name.endswith("10gMetaClassE") or name.startswith("__ZTV"):
                addresses += f".globl {name}\n.set {name}, {va:#x}\n"
            else:
                addresses += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
                text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
        for name, target_sym in sorted((native_aliases or {}).items()):
            text += f".globl {name}\n{name}:\n bti c\n b {target_sym}\n"
        bs = out_dir / f"{prefix}-bindings.S"
        ads = out_dir / f"{prefix}-addresses.S"
        bo = out_dir / f"{prefix}-bindings.o"
        ao = out_dir / f"{prefix}-addresses.o"
        bs.write_text(text or ".text\n")
        ads.write_text(addresses)
        for s, o in ((bs, bo), (ads, ao)):
            subprocess.run(["xcrun", "clang", "-target", "arm64e-apple-ios18.0", "-isysroot", SDKROOT_IOS, "-c", str(s), "-o", str(o)], check=True)
        return [bo, ao]

    # A. desktop-gmu.a (11 GMU/SDE objects from nt01-kit)
    gmu_inc = [
        f"-I{KIT_SRC / 'adreno-nt01'}",
        f"-I{KIT_SRC / 'gmu'}",
        f"-I{SRC_ROOT / 'gmu/clock'}",
        f"-I{KIT_SRC / 'gmu/clock'}",
        f"-I{SRC_ROOT / 'gmu/firmware'}",
        f"-I{KIT_SRC / 'gmu/firmware'}",
        f"-I{KIT_SRC / 'gmu/gfx'}",
        f"-I{KIT_SRC / 'gmu/gfx/command-buffer'}",
        f"-I{KIT_SRC / 'gmu/gfx/registry'}",
        f"-I{KIT_SRC / 'gmu/integration'}",
        f"-I{KIT_SRC / 'gmu/manager'}",
        f"-I{KIT_SRC / 'package'}",
        f"-I{KIT_SRC / 'wifi'}",
        f"-I{KIMI_CORE / 'drivers/Adreno740'}",
        f"-I{KIMI_CORE / 'kits/AdrenoFirmware'}",
        f"-I{KIMI_CORE / 'kits/AdrenoPM4'}",
        f"-I{KIMI_CORE / 'kits/ArmSmmu4K'}",
        f"-I{SRC_ROOT / 'Sm8550Platform'}",
        f"-I{KIMI_TREE / 'drivers/Adreno740'}",
        f"-I{KIMI_TREE / 'kits/AdrenoFirmware'}",
        f"-I{KIMI_TREE / 'kits/AdrenoPM4'}",
        f"-I{KIMI_TREE / 'kits/ArmSmmu4K'}",
        f"-I{KIMI_TREE / 'build/sheng-source-storage/headers/include'}",
        f"-I{SRC_ROOT / 'unixnu/kits/VerifiedRoot/include'}",
        f"-I{SRC_ROOT / 'unixnu/drivers/VirtioMmioBlock'}",
        f"-I{XNU_SRC / 'osfmk'}",
    ]
    gmu_sources = [
        (KIT_SRC / "gmu/clock/Nt01SdeResourceProbe.cpp", "-Oz"),
        (KIT_SRC / "gmu/integration/Nt01DisplayCmdDb.cpp", "-O2"),
        (SRC_ROOT / "gmu/clock/Nt01GmuResources.cpp", "-Oz"),
        (KIT_SRC / "gmu/firmware/Nt01GmuRelease.cpp", "-O2"),
        (KIT_SRC / "gmu/firmware/Nt01GmuBuiltin.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/Nt01GfxStore.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/Nt01Scratch.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/registry/Nt01AllocRegistry.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/registry/Nt01AllocScratch.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/FourPagePool.cpp", "-Oz"),
        (KIT_SRC / "gmu/gfx/command-buffer/Nt01GmuCommandBuffer.cpp", "-Oz"),
    ]
    gmu_objs = [
        compile_one(cxx_rec, s, DRV_BUILD / "gmu" / f"{s.stem}.o", gmu_inc, [], env_c, opt=opt)
        for s, opt in gmu_sources
    ]
    lib_desktop_gmu = archive(DRV_BUILD / "desktop-gmu.a", gmu_objs, env_ar)

    # B. libAdreno740.a (rebuilt cleanly against xnu-11417 + ioaccelerator-base-abi-22G100.json)
    adreno_trace_hash = hashlib.sha256()
    for p in sorted((KIMI_TREE / "drivers/Adreno740").glob("Native*")):
        if p.is_file():
            adreno_trace_hash.update(p.name.encode())
            adreno_trace_hash.update(p.read_bytes())
    adreno_trace_id = adreno_trace_hash.hexdigest()[:16]
    adreno_inc = [
        f"-I{KIT_SRC / 'adreno-nt01'}",
        f"-I{KIMI_TREE / 'drivers/Adreno740'}",
        f"-I{KIMI_CORE / 'drivers/Adreno740'}",
        f"-I{KIMI_TREE / 'drivers/AdrenoMetal'}",
        f"-I{KIMI_CORE / 'kits/AdrenoFirmware'}",
        f"-I{KIMI_TREE / 'kits/AdrenoFirmware'}",
        f"-I{KIMI_TREE / 'kits/AdrenoPM4'}",
        f"-I{KIMI_TREE / 'kits/ArmSmmu4K'}",
        f"-I{KIMI_TREE / 'kits/sheng'}",
        f"-I{KIMI_TREE / 'kits/Sm8550Platform'}",
        f"-I{SRC_ROOT / 'Sm8550Platform'}",
        f"-I{KIMI_TREE / 'build/sheng-gmu'}",
        f"-I{KIMI_TREE / 'build/sheng-gpu-smmu'}",
        f"-I{KIT_SRC / 'drivers/GopFramebuffer'}",
        f"-I{XNU_SRC / 'osfmk'}",
    ]
    adreno_overrides = {
        "NativeAdrenoPublish.cpp",
        "NativeAdrenoGpuContext.cpp",
        "NativeAdrenoSubmit.cpp",
        "NativeAdrenoSmmuService.cpp",
        "NativeAdrenoMemory.cpp",
    }
    adreno_c_sources = [
        SRC_ROOT / "Sm8550Platform/ShengGmu.c",
        SRC_ROOT / "Sm8550Platform/ShengGmuCommandDb.c",
        KIT_SRC / "package/ShengGmuVotes.c",
        KIMI_CORE / "kits/AdrenoFirmware/AdrenoHfi.c",
        KIMI_CORE / "kits/AdrenoFirmware/AdrenoHfiStartup.c",
        KIMI_CORE / "kits/AdrenoFirmware/AdrenoHfiVotes.c",
        KIMI_CORE / "kits/AdrenoFirmware/AdrenoFirmware.c",
        KIMI_CORE / "kits/AdrenoPM4/AdrenoPM4.c",
    ]
    for smmu_c in sorted((KIMI_CORE / "kits/ArmSmmu4K").glob("ArmSmmu4K*.c")):
        if smmu_c.name == "ArmSmmu4KContext.c":
            adreno_c_sources.append(KIT_SRC / "adreno-nt01/ArmSmmu4KContext.c")
        else:
            adreno_c_sources.append(smmu_c)

    adreno_objs: list[Path] = [
        compile_one(c_rec, src, DRV_BUILD / "adreno" / f"{src.stem}.kit.o", adreno_inc, [f"-DNATIVE_GPU_BUILD_ID=0x{adreno_trace_id}ULL"], env_c, opt="-Oz")
        for src in adreno_c_sources
    ]
    compat_hdr = DRV_BUILD / "adreno/NativeAdrenoXnu18Compat.h"
    compat_hdr.parent.mkdir(parents=True, exist_ok=True)
    compat_hdr.write_text(
        "#pragma once\n"
        "#include <kern/task.h>\n"
        "#include <sys/resource_private.h>\n"
        "#ifndef PRIO_DARWIN_GPU_BACKGROUND\n"
        "#define PRIO_DARWIN_GPU_BACKGROUND 0x4\n"
        "#endif\n"
        "#ifndef PRIO_DARWIN_GPU_UTILITY\n"
        "#define PRIO_DARWIN_GPU_UTILITY 0x8\n"
        "#endif\n"
        "static inline int32_t task_get_gpu_role(task_t task) {\n"
        "    return task_is_gpu_denied(task) ? PRIO_DARWIN_GPU_DENY : PRIO_DARWIN_GPU_ALLOW;\n"
        "}\n"
    )
    for cpp_src in sorted((KIMI_TREE / "drivers/Adreno740").glob("NativeAdreno*.cpp")):
        if cpp_src.name in ("NativeAdrenoClient.cpp", "NativeAdrenoAccelerator.cpp") or cpp_src.name.endswith("Test.cpp"):
            continue
        src_override = SRC_ROOT / "adreno-nt01" / cpp_src.name
        if src_override.exists():
            actual_src = src_override
        elif cpp_src.name in adreno_overrides:
            actual_src = KIT_SRC / "adreno-nt01" / cpp_src.name
        else:
            actual_src = cpp_src
        out_name = "NativeAdreno.o" if cpp_src.name == "NativeAdrenoService.cpp" else f"{cpp_src.stem}.o"
        opt_lvl = "-O2"
        extra_cpp = [f"-DNATIVE_GPU_BUILD_ID=0x{adreno_trace_id}ULL"]
        if cpp_src.name == "NativeAdrenoUserClient.cpp":
            extra_cpp += ["-include", str(compat_hdr)]
        adreno_objs.append(
            compile_one(cxx_rec, actual_src, DRV_BUILD / "adreno" / out_name, adreno_inc, extra_cpp, env_c, opt=opt_lvl)
        )
    fw_o = DRV_BUILD / "adreno/firmware.o"
    fw_o.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(KIMI_TREE / "build/adreno740/firmware.o", fw_o)
    adreno_objs.append(fw_o)

    accel_abi = json.loads((ABI_DIR / "ioaccelerator-base-abi-22G100.json").read_text())
    accel_raw_o = compile_one(
        cxx_rec,
        KIMI_TREE / "drivers/Adreno740/NativeAdrenoAccelerator.cpp",
        DRV_BUILD / "adreno/NativeAdrenoAccelerator.o",
        adreno_inc + ["-Wno-overloaded-virtual"],
        [],
        env_c,
        opt="-Oz",
    )
    accel_syms = object_symbols(accel_raw_o.read_bytes())
    accel_slide = int(accel_abi["collection_slide"], 16)
    accel_bindings_all = {
        "__ZN15IOAcceleratorESC2EPK11OSMetaClass": int(accel_abi["protected_compatible_constructor_aliases"][0], 16) + accel_slide,
        "__ZN15IOAcceleratorESD2Ev": int(accel_abi["nondeleting_destructor"], 16) + accel_slide,
        "__ZN15IOAcceleratorES10gMetaClassE": int(accel_abi["metaclass"], 16) + accel_slide,
    }
    accel_undef = {n for n, _, k in accel_syms if k == 1 and "15IOAcceleratorES" in n}
    if accel_undef - set(accel_bindings_all):
        raise SystemExit(f"Unexpected IOAcceleratorES imports: {sorted(accel_undef - set(accel_bindings_all))}")
    adreno_objs += emit_abi_binding_objs(
        DRV_BUILD / "adreno",
        "adreno-original",
        {n: v for n, v in accel_bindings_all.items() if n in accel_undef},
        {"__ZN15IOAcceleratorES10gMetaClassE"},
    )
    adreno_objs.append(deferred_driver(accel_raw_o, "NativeAdrenoAccelerator.cpp"))
    lib_adreno = archive(DRV_BUILD / "libAdreno740.a", adreno_objs, env_ar)

    # C. libPhase3bDisplayHidAes.a (Display + HID/Touch + SoftwareAES + Clock/Power)
    disp_abi_dir = DRV_BUILD / "display"
    disp_abi_dir.mkdir(parents=True, exist_ok=True)
    fb_abi = json.loads((ABI_DIR / "legacy-display-22G100.json").read_text())
    fb_base = fb_abi.get("base_slots", 168)
    fb_slide = int(fb_abi["collection_slide"], 16)
    fb_slots = [(int(t, 16), int(d, 16)) for t, d in fb_abi["slots"]]
    fb_pure_target = int(fb_abi["pure_target"], 16)
    fb_pure = {i for i, (t, _) in enumerate(fb_slots) if t == fb_pure_target}
    fb_protos = {
        "isMainDisplay": "bool isMainDisplay()",
        "getDotPitch": "IOReturn getDotPitch(uint32_t *)",
        "setNotifyTagMaskGated": "IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t)=0",
        "supportedFrameInfo": "IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0",
        "getDisplayDimensions": "void getDisplayDimensions(uint32_t *,uint32_t *)",
        "startHardware": "bool startHardware()",
        "kickSwapQueue": "void kickSwapQueue()",
        "completeCurrentSwap": "void completeCurrentSwap()",
        "validateSwap": "bool validateSwap(const OriginalLegacySwapRequest *)",
        "getRefreshAttributes": "bool getRefreshAttributes(uint64_t *,bool)",
        "setFrameInfoNotificationState": "IOReturn setFrameInfoNotificationState(void *,bool)=0",
        "doFrameInfoNotify": "IOReturn doFrameInfoNotify(void *,const void *)=0",
        "useFrameInfoDataQueue": "bool useFrameInfoDataQueue()",
        "collectCompletionReports": "IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0",
        "applyStateRequest": "int applyStateRequest(OriginalLegacyStateRequest *,bool)",
        "cancelSwapsAfterTimeout": "bool cancelSwapsAfterTimeout()",
        "create_default_fb_surface": "void create_default_fb_surface()",
    }
    fb_by_slot = {slot: name for name, slot in fb_abi["methods"].items()}
    fb_renames = []
    for base_name, (mangled_name, mangled_suf) in fb_abi["names"].items():
        slot_idx = fb_abi["methods"].get(base_name) or int(base_name[len("opaque"):])
        if discriminator(f"_ZN25IOMobileFramebufferLegacy{len(mangled_name)}{mangled_name}{mangled_suf}") != fb_slots[slot_idx][1]:
            raise SystemExit(f"Display ABI name hash mismatch at slot {slot_idx}: {mangled_name}")
        fb_renames.append(f"#define {base_name} {mangled_name}\n")
    D_off, R_off, N_off = fb_abi["display"], fb_abi["request"], fb_abi["notify"]
    fb_leaves = " ".join(f"LEAF({i})" for i in fb_abi["leaves"])
    fb_hdr = f"""// Generated from legacy-display-22G100.json
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyFrameInfoClients={D_off['frameinfo_clients']},kLegacyVsyncClients={D_off['vsync_clients']};
static constexpr unsigned kRequestRect0={R_off['rect0']},kRequestRect1={R_off['rect1']},kRequestMasks={R_off['masks']},kRequestOptions={R_off['options']},kRequestDims={R_off['dims']},kRequestSwapId={R_off['swap_id']},kRequestSurfaces={R_off['surfaces']};
static constexpr unsigned kNotifyAsyncReference={N_off['async_reference']},kNotifyActive={N_off['active']},kNotifyMask={N_off['mask']};
#define NATIVE_LEGACY_LEAVES(LEAF) {fb_leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D_off['default_surface']};
{"".join(fb_renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{fb_abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D_off['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D_off['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D_off['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D_off['head']},sizeof(request));return request;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D_off['current']},8);memcpy(&head,self+{D_off['head']},8);memcpy(&tail,self+{D_off['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R_off['next']},8);memcpy(&previous,bytes+{R_off['prev']},8);
  if(previous!=self+{D_off['head']})return false;
  if(next) {{
   const void *link=self+{D_off['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R_off['prev']},&link,8);
  }} else if(tail!=bytes+{R_off['next']})return false;
  memcpy(self+{D_off['current']},&request,8);
  if(next) {{memcpy(self+{D_off['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D_off['head']};memcpy(self+{D_off['head']},&empty,8);memcpy(self+{D_off['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
"""
    for idx in range(fb_base, len(fb_slots)):
        if idx in fb_by_slot:
            fb_hdr += f" virtual {fb_protos[fb_by_slot[idx]]};\n"
        elif idx in fb_pure:
            fb_hdr += f' virtual __attribute__((noreturn)) void opaque{idx}()=0;\n'
        else:
            fb_hdr += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{idx}();\n'
    fb_hdr += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={fb_abi["instance_size"]},"Actual original instance extent");\n'
    (disp_abi_dir / "OriginalLegacyFramebufferABI.h").write_text(fb_hdr)

    nld_src_copy = disp_abi_dir / "NativeLegacyDisplay.cpp"
    nld_src = (SRC_ROOT / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp") if (SRC_ROOT / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp").exists() else (KIT_SRC / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp")
    shutil.copy2(nld_src, nld_src_copy)
    nld_inc = [f"-I{disp_abi_dir}", f"-I{KIT_SRC / 'drivers/GopFramebuffer'}", f"-I{KIT_SRC / 'package'}", f"-I{XNU_SRC / 'osfmk'}"]
    nld_o = compile_one(cxx_rec, nld_src_copy, disp_abi_dir / "NativeLegacyDisplay.o", nld_inc, [], env_c, opt="-O2")
    nld_raw = nld_o.read_bytes()
    nld_syms = object_symbols(nld_raw)
    nld_vt = object_vtable(nld_raw, nld_syms, "__ZTV19NativeLegacyDisplay", len(fb_slots) + 1)
    if not all(nld_vt[:len(fb_slots)]) or nld_vt[len(fb_slots)] is not None:
        raise SystemExit(f"NativeLegacyDisplay vtable size mismatch (expected {len(fb_slots)})")
    fb_bindings = {k: int(v, 16) + fb_slide for k, v in fb_abi["bindings"].items()}
    fb_family = range(int(fb_abi["family_text"][0], 16), int(fb_abi["family_text"][1], 16))
    for i, (sym_name, word) in enumerate(nld_vt[:len(fb_slots)]):
        if not ((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xFFFF) == fb_slots[i][1])):
            raise SystemExit(f"Display slot {i} ({sym_name}) diversity mismatch: got {(word >> 32) & 0xFFFF:#x} want {fb_slots[i][1]:#x}")
        if sym_name.startswith(("__ZN19NativeLegacyDisplay", "__ZNK19NativeLegacyDisplay")):
            continue
        elif "25IOMobileFramebufferLegacy" in sym_name:
            if i in fb_pure:
                raise SystemExit(f"Unimplemented pure display slot {i}: {sym_name}")
            fb_bindings.setdefault(sym_name, fb_slots[i][0] + fb_slide)
        elif i >= fb_base or fb_slots[i][0] in fb_family:
            raise SystemExit(f"Unexpected inherited slot {i}: {sym_name}")
    nld_undef = {n for n, _, k in nld_syms if k == 1 and "IOMobileFramebufferLegacy" in n}
    if nld_undef - set(fb_bindings):
        raise SystemExit(f"Unbound IOMobileFramebufferLegacy symbols: {sorted(nld_undef - set(fb_bindings))}")
    phase3b_objs: list[Path] = []
    phase3b_objs += emit_abi_binding_objs(disp_abi_dir, "display-original", fb_bindings, {"__ZN25IOMobileFramebufferLegacy10gMetaClassE", "__ZTV25IOMobileFramebufferLegacy"})
    phase3b_objs.append(deferred_driver(nld_o, "NativeLegacyDisplay.cpp"))

    # HID (NativeHidInput.cpp against hid-device-22G100.json)
    hid_abi_dir = DRV_BUILD / "hid"
    hid_abi = json.loads((ABI_DIR / "hid-device-22G100.json").read_text())
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi["slots"]]
    hid_slide = int(hid_abi["collection_slide"], 16)
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == int(hid_abi["pure_target"], 16)}
    hid_inc = [
        f"-I{KIMI_TREE / 'build/sheng-source-drivers/headers/include'}",
        f"-I{KIT_SRC / 'package'}",
        f"-I{KIT_SRC / 'drivers/ShengHidInput'}",
        f"-I{XNU_SRC / 'osfmk'}",
        "-idirafter",
        "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks/Kernel.framework/Versions/A/Headers",
    ]
    hid_o = compile_one(cxx_rec, ROOT / "hw/src/drivers/ShengHidInput/NativeHidInput.cpp", hid_abi_dir / "NativeHidInput.o", hid_inc, ["-DNATIVE_HID_SOURCE_API=1"], env_c, opt="-Oz")
    hid_raw = hid_o.read_bytes()
    hid_syms = object_symbols(hid_raw)
    hid_bindings = {k: int(v, 16) + hid_slide for k, v in hid_abi["bindings"].items()}
    hid_by_div: dict[int, list[int]] = {}
    for idx, (_, d) in enumerate(hid_slots):
        hid_by_div.setdefault(d, []).append(idx)
    hid_vt_names = [n for n, _, k in hid_syms if n.startswith("__ZTV") and k != 1 and "9MetaClassE" not in n]
    hid_slot_of: dict[str, int] = {}
    for vt_n in hid_vt_names:
        for idx, ent in enumerate(object_vtable(hid_raw, hid_syms, vt_n, len(hid_slots))):
            if ent and "11IOHIDDevice" in ent[0]:
                hid_slot_of[ent[0]] = idx
    for name in sorted({n for n, _, k in hid_syms if k == 1 and "11IOHIDDevice" in n} - set(hid_bindings)):
        slot_idx = hid_slot_of[name] if name in hid_slot_of else hid_by_div[discriminator(name[1:])][0]
        if slot_idx in hid_pure:
            raise SystemExit(f"Abstract HID slot referenced: {name} at {slot_idx}")
        hid_bindings[name] = hid_slots[slot_idx][0] + hid_slide
    for vt_n in hid_vt_names:
        ents = object_vtable(hid_raw, hid_syms, vt_n, len(hid_slots))
        if not all(ents):
            raise SystemExit(f"Incomplete HID vtable {vt_n}")
        for idx, (sym_name, word) in enumerate(ents):
            if ((word >> 32) & 0xFFFF) != hid_slots[idx][1]:
                raise SystemExit(f"HID {vt_n} slot {idx} ({sym_name}) diversity mismatch")
    hid_native_aliases = {"__ZN11IOHIDDevice12didTerminateEP9IOServicejPb": "__ZN9IOService12didTerminateEPS_jPb"}
    for alias_name in list(hid_native_aliases):
        hid_bindings.pop(alias_name, None)
    phase3b_objs += emit_abi_binding_objs(
        hid_abi_dir,
        "hid",
        hid_bindings,
        {"__ZN11IOHIDDevice10gMetaClassE", "__ZTV11IOHIDDevice"},
        native_aliases=hid_native_aliases,
    )
    phase3b_objs.append(deferred_driver(hid_o, "NativeHidInput.cpp"))

    # SoftwareAES (NativeAES.cpp against software-aes-22G100.json)
    aes_abi_dir = DRV_BUILD / "aes"
    aes_abi = json.loads((ABI_DIR / "software-aes-22G100.json").read_text())
    aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi["slots"]]
    aes_slide = int(aes_abi["collection_slide"], 16)
    aes_pure = int(aes_abi["pure_target"], 16)
    aes_o = compile_one(
        cxx_rec,
        KIT_SRC / "drivers/SoftwareAES/NativeAES.cpp",
        aes_abi_dir / "NativeAES.o",
        [f"-I{KIT_SRC / 'drivers/SoftwareAES'}", f"-I{XNU_SRC / 'osfmk'}"],
        ["-DNATIVE_AES_DARWIN26=1"],
        env_c,
        opt="-Oz",
    )
    aes_raw = aes_o.read_bytes()
    aes_syms = object_symbols(aes_raw)
    aes_bindings = {k: int(v, 16) + aes_slide for k, v in aes_abi["bindings"].items()}
    aes_family = ("19IOCryptoAccelerator", "16IOAESAccelerator")
    aes_ents = object_vtable(aes_raw, aes_syms, "__ZTV9NativeAES", len(aes_slots) + 1)
    if not all(aes_ents[:len(aes_slots)]) or aes_ents[len(aes_slots)] is not None:
        raise SystemExit(f"__ZTV9NativeAES slot count mismatch (expected {len(aes_slots)})")
    for idx, (sym_name, word) in enumerate(aes_ents[:len(aes_slots)]):
        if ((word >> 32) & 0xFFFF) != aes_slots[idx][1]:
            raise SystemExit(f"AES slot {idx} ({sym_name}) diversity mismatch")
        if sym_name.startswith(("__ZN9NativeAES", "__ZNK9NativeAES")):
            continue
        if any(c in sym_name for c in aes_family):
            if aes_slots[idx][0] == aes_pure:
                raise SystemExit(f"Unimplemented abstract AES slot {idx}: {sym_name}")
            aes_bindings.setdefault(sym_name, aes_slots[idx][0] + aes_slide)
    aes_used = {n for n, _, k in aes_syms if k == 1 and any(c in n for c in aes_family)}
    aes_used |= {e[0] for e in aes_ents[:len(aes_slots)] if not e[0].startswith(("__ZN9NativeAES", "__ZNK9NativeAES")) and any(c in e[0] for c in aes_family)}
    if aes_used - set(aes_bindings):
        raise SystemExit(f"Unbound AES symbols: {sorted(aes_used - set(aes_bindings))}")
    phase3b_objs += emit_abi_binding_objs(aes_abi_dir, "aes", {n: aes_bindings[n] for n in aes_used}, set())
    phase3b_objs.append(deferred_driver(aes_o, "NativeAES.cpp"))

    # Display/GPU/HID/Clock/Power probes & support drivers
    board_inc = [
        f"-I{KIT_SRC / 'package'}",
        f"-I{KIT_SRC / 'drivers/GopFramebuffer'}",
        f"-I{KIT_SRC / 'drivers/ShengNovatekTouch'}",
        f"-I{KIT_SRC / 'drivers/ShengHidInput'}",
        f"-I{KIMI_CORE / 'drivers/QcomGeniSpi'}",
        f"-I{XNU_SRC / 'osfmk'}",
    ]
    probe_dir = DRV_BUILD / "phase3b"
    probe_dir.mkdir(parents=True, exist_ok=True)
    phase3b_objs.append(compile_one(cxx_rec, KIMI_TREE / "build/native-legacy-display/LegacyDisplaySupport27.cpp", probe_dir / "LegacyDisplaySupport27.o", board_inc, [], env_c, opt="-Oz"))
    phase3b_objs.append(compile_one(cxx_rec, KIT_SRC / "package/LegacyDisplayProbe.cpp", probe_dir / "LegacyDisplayProbe.o", board_inc, ["-DNT01_WITH_DESKTOP_GMU=1"], env_c, opt="-Oz"))
    gop_o = compile_one(cxx_rec, KIMI_CORE / "drivers/GopFramebuffer/NativeGOPPresenter.cpp", probe_dir / "NativeGOPPresenter.o", board_inc, [], env_c, opt="-Oz")
    phase3b_objs.append(deferred_driver(gop_o, "NativeGOPPresenter.cpp"))
    key_o = compile_one(cxx_rec, SRC_ROOT / "unixnu/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp", probe_dir / "NativeKeyStoreEvents.o", board_inc, [], env_c, opt="-Oz")
    phase3b_objs.append(deferred_driver(key_o, "NativeKeyStoreEvents.cpp"))
    bl_o = compile_one(cxx_rec, SRC_ROOT / "package/AppleARMBacklight.cpp", probe_dir / "AppleARMBacklight.o", board_inc, [], env_c, opt="-Oz")
    phase3b_objs.append(deferred_driver(bl_o, "AppleARMBacklight.cpp"))

    for stem, extra in (
        ("KeyStoreProbe", []),
        ("BacklightProbe", []),
        ("DisplayTimingProbe", []),
        ("GpuMemoryPool", []),
        ("CpuFreqProbe", []),
        ("BoardClock", []),
        ("HidInputProbe", []),
        ("SoftwareAesProbe", []),
        ("GpuPowerProbe", adreno_inc),
    ):
        src_cpp = (SRC_ROOT / "package" / f"{stem}.cpp") if (SRC_ROOT / "package" / f"{stem}.cpp").exists() else (KIT_SRC / "package" / f"{stem}.cpp")
        phase3b_objs.append(compile_one(cxx_rec, src_cpp, probe_dir / f"{stem}.o", board_inc + extra, [], env_c, opt="-O2"))
    compat_inc = probe_dir / "compat"
    (compat_inc / "sys").mkdir(parents=True, exist_ok=True)
    (compat_inc / "sys/kern_control_private.h").write_text("#pragma once\n#include <sys/kern_control.h>\n")

    periph_objs: list[Path] = []
    for stem, extra in (
        ("TouchProbe", []),
        ("Nt01TlmmPdc", []),
        ("ButtonProbe", ["-DNT01_BUTTONS"]),
        ("ShengSleep", ["-DNT01_SLEEP"]),
        ("AdspProbe", ["-DNT01_MANAGED_ADSP=1"]),
        ("BatteryProbe", []),
        ("AudioProbe", ["-DNT01_AUDIO=1"]),
        ("CameraProbe", []),
        ("BluetoothProbe", []),
        ("WifiProbe", []),
    ):
        use_kit_only = stem in ("AdspProbe", "BatteryProbe", "AudioProbe", "CameraProbe", "BluetoothProbe", "WifiProbe")
        src_p3b = (KIT_SRC / "package" / f"{stem}.cpp") if use_kit_only else (
            (SRC_ROOT / "package" / f"{stem}.cpp") if (SRC_ROOT / "package" / f"{stem}.cpp").exists() else (KIT_SRC / "package" / f"{stem}.cpp")
        )
        inc_p3b = list(board_inc)
        if stem == "TouchProbe":
            inc_p3b = [f"-I{SRC_ROOT / 'package'}", *inc_p3b]
        elif stem == "BluetoothProbe":
            inc_p3b = [f"-I{KIT_SRC / 'drivers/QcaBluetooth/include'}", *inc_p3b]
        elif stem == "WifiProbe":
            inc_p3b = [f"-I{compat_inc}", f"-I{KIT_SRC / 'wifi'}", f"-I{KIT_SRC / 'wifi/ath12k-include'}", f"-I{XNU_SRC / 'bsd'}", *inc_p3b]
        obj_p = compile_one(cxx_rec, src_p3b, probe_dir / f"{stem}.o", inc_p3b, extra, env_c, opt="-Oz")
        if use_kit_only:
            periph_objs.append(obj_p)
        else:
            phase3b_objs.append(relocate_cstrings(obj_p, "__p3b_str"))

    # Deferred IOKit peripheral services (registered on demand by their probes)
    for stem, inc_extra, cflags_extra in (
        ("ShengBattery", [], []),
        ("ShengAudioService", [], ["-DNT01_AUDIO=1"]),
        ("Nt01CameraService", [], []),
        ("WifiNet", [f"-I{compat_inc}", f"-I{KIT_SRC / 'wifi'}", f"-I{KIT_SRC / 'wifi/ath12k-include'}", f"-I{XNU_SRC / 'bsd'}"], []),
    ):
        src_def = KIT_SRC / "package" / f"{stem}.cpp"
        def_o = compile_one(cxx_rec, src_def, probe_dir / f"{stem}.o", [*inc_extra, *board_inc], cflags_extra, env_c, opt="-Oz")
        periph_objs.append(deferred_driver(def_o, f"{stem}.cpp"))

    # Pure C peripheral transport / codec / table support modules
    for stem in (
        "QcomMdt",
        "QcomQrtr",
        "ShengQrtr",
        "QcomSmem",
        "QcomSmp2p",
        "QcomGlink",
        "QcomQmp",
        "ShengBattmgr",
        "ShengChargeAuth",
        "ShengGpr",
        "ShengAudioReach",
        "ShengCs35l43",
        "Nt01Aw882xx",
        "Nt01CameraTables",
        "MhiBoot",
    ):
        periph_objs.append(compile_one(c_rec, KIT_SRC / "package" / f"{stem}.c", probe_dir / f"{stem}.o", board_inc, [], env_c, opt="-Oz"))

    # VFS-backed firmware readers (compiled with BSD kernel flags)
    for stem in ("AdspFirmware", "BluetoothFirmware", "WifiFirmware"):
        periph_objs.append(compile_one(bsd_rec, KIT_SRC / "package" / f"{stem}.c", probe_dir / f"{stem}.o", board_inc, [], env_c, opt="-Oz"))

    # Prebuilt freestanding C driver objects for QcaBluetooth and Ath12kWifi
    board_prebuilt = KIMI_TREE / "build/native-legacy-display/board"
    for sub in ("qca-bluetooth", "ath12k-wifi"):
        sub_objs = sorted((board_prebuilt / sub).glob("*.o"))
        if not sub_objs:
            raise SystemExit(f"Missing prebuilt objects in {board_prebuilt / sub}")
        periph_objs.extend(sub_objs)

    # Relocate peripheral driver __TEXT,__text into __QCOM_EXEC,__text so native __TEXT_EXEC never overlaps retained KEXTs
    periph_merged = probe_dir / "periph_qcom_exec.o"
    subprocess.run(
        [
            "xcrun",
            "ld",
            "-r",
            "-arch",
            "arm64e",
            "-rename_section",
            "__TEXT",
            "__text",
            "__QCOM_EXEC",
            "__text",
            "-rename_section",
            "__TEXT",
            "__cstring",
            "__DATA",
            "__p3b_str",
            "-rename_section",
            "__TEXT",
            "__const",
            "__DATA",
            "__p3b_tconst",
            "-rename_section",
            "__DATA",
            "__const",
            "__DATA",
            "__p3b_dconst",
            "-o",
            str(periph_merged),
            *[str(o) for o in periph_objs],
        ],
        check=True,
    )
    phase3b_objs.append(periph_merged)

    fw_bin = (KIT_SRC / "firmware/novatek/novatek_nt01_ts_fw.bin").read_bytes()
    nvt_fw_c = probe_dir / "NvtFirmware.c"
    nvt_fw_c.write_text(
        "#include <stdint.h>\n"
        f"const uint32_t native_touch_firmware_size = {len(fw_bin)}u;\n"
        f"const uint8_t native_touch_firmware[{len(fw_bin)}] = {{{','.join(str(b) for b in fw_bin)}}};\n"
    )
    phase3b_objs.append(compile_one(c_rec, nvt_fw_c, probe_dir / "NvtFirmware.o", board_inc, [], env_c, opt="-Oz"))
    phase3b_objs.append(compile_one(c_rec, KIMI_CORE / "drivers/QcomGeniSpi/GeniSpi.c", probe_dir / "GeniSpi.o", board_inc, [], env_c, opt="-Oz"))
    phase3b_objs.append(compile_one(c_rec, KIT_SRC / "drivers/ShengNovatekTouch/NvtProtocol.c", probe_dir / "NvtProtocol.o", board_inc, [], env_c, opt="-Oz"))
    phase3b_objs.append(compile_one(cxx_rec, KIT_SRC / "drivers/ShengNovatekTouch/Nt01NvtContact.cpp", probe_dir / "Nt01NvtContact.o", board_inc, [], env_c, opt="-O2"))
    phase3b_objs.append(compile_one(c_rec, KIT_SRC / "package/QcomRpmh.c", probe_dir / "QcomRpmh.o", board_inc, [], env_c, opt="-Oz"))
    phase3b_objs.append(compile_one(c_rec, KIT_SRC / "package/GeniI2c.c", probe_dir / "GeniI2c.o", board_inc, [], env_c, opt="-Oz"))

    weak_p3b_c = probe_dir / "Phase3bWeakDefaults.c"
    weak_p3b_c.write_text(
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "#define WEAK_DEFAULT __attribute__((weak, visibility(\"hidden\")))\n"
        "WEAK_DEFAULT void sheng_keyboard_probe(void) {}\n"
        "WEAK_DEFAULT void sheng_thermal_level_probe(void) {}\n"
        "WEAK_DEFAULT void sheng_thermal_probe(void) {}\n"
        "WEAK_DEFAULT void sheng_usb_probe(void) {}\n"
        "WEAK_DEFAULT void sheng_video_probe(void) {}\n"
        "WEAK_DEFAULT void sheng_pmgr_run(void) {}\n"
        "WEAK_DEFAULT void native_offline_gpu_publish(void) {}\n"
        "WEAK_DEFAULT void native_mobile_display_provider_probe(void) {}\n"
        "WEAK_DEFAULT void nt01_time_attach(volatile uint32_t *dst, uint32_t tag) { (void)dst; (void)tag; }\n"
        "WEAK_DEFAULT void *nt01_amx_task = NULL;\n"
        "WEAK_DEFAULT void *nt01_ipi_stats_ptr = NULL;\n"
        "WEAK_DEFAULT void *nt01_sipi_stats_ptr = NULL;\n"
        "WEAK_DEFAULT void *nt01_tcall_stats_ptr = NULL;\n"
        "WEAK_DEFAULT bool sm8550_apps_smmu_lock(void) { return true; }\n"
        "WEAK_DEFAULT void sm8550_apps_smmu_unlock(void) {}\n"
        "WEAK_DEFAULT void __ubsan_handle_add_overflow_minimal(void) {}\n"
        "WEAK_DEFAULT void qcom_dwc3_vbus(int on) { (void)on; }\n"
        "WEAK_DEFAULT uint32_t qcom_ucsi_start(uint8_t *out) { (void)out; return 0; }\n"
        "WEAK_DEFAULT uint32_t qcom_ucsi_receive(const uint8_t *in, uint32_t len, uint8_t *out) { (void)in; (void)len; (void)out; return 0; }\n"
        "WEAK_DEFAULT uint32_t qcom_ucsi_tick(uint8_t *out) { (void)out; return 0; }\n"
        "WEAK_DEFAULT bool qcom_ucsi_polling(void) { return false; }\n"
        "WEAK_DEFAULT uint32_t qcom_ucsi_request_data_host(uint8_t *out) { (void)out; return 0; }\n"
        "WEAK_DEFAULT int qcom_ucsi_data_host(void) { return -95; }\n"
        "WEAK_DEFAULT bool qcom_ucsi_connection(uint32_t *g, uint32_t *s) { (void)g; (void)s; return false; }\n"
    )
    phase3b_objs.append(compile_one(c_rec, weak_p3b_c, probe_dir / "Phase3bWeakDefaults.o", [], [], env_c, opt="-Oz"))
    lib_display = archive(DRV_BUILD / "libPhase3bDisplayHidAes.a", phase3b_objs, env_ar)

    # 6. libShengSourceStorage.a
    pkg_dir = SRC_ROOT / "package"
    vroot_inc = SRC_ROOT / "unixnu/kits/VerifiedRoot"
    vmmio_dir = SRC_ROOT / "unixnu/drivers/VirtioMmioBlock"
    stor_inc = [
        f"-I{KIT_STORAGE / 'headers/include'}",
        f"-I{vroot_inc / 'include'}",
        f"-I{vmmio_dir}",
        f"-I{pkg_dir}",
        f"-I{XNU_SRC / 'osfmk'}",
    ]
    stor_flags = [
        "-DNATIVE_UFS_SOURCE_API=1",
        "-DNATIVE_VERIFIED_BLOCK=1",
        "-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1",
        "-DNATIVE_VERIFIED_POLICY_HANDOFF=1",
        "-DNATIVE_BOOT_PROCESS_CAPTURE=1",
    ]
    smmu_inc = [f"-I{SRC_ROOT / 'drivers/QcomAppsSmmu/include'}", *stor_inc]
    ufs_inc = [
        f"-I{SRC_ROOT / 'drivers/QcomUfs/include'}",
        f"-I{SRC_ROOT / 'drivers/QcomUfs/core'}",
        f"-I{SRC_ROOT / 'drivers/QcomUfs/platform'}",
        f"-I{SRC_ROOT / 'drivers/QcomUfs/iokit'}",
        f"-I{SRC_ROOT / 'drivers/QcomAppsSmmu/include'}",
        *stor_inc,
    ]

    ioblk_o = deferred_driver(
        compile_one(
            cxx_rec,
            KIT_STORAGE / "IOBlockStorageDevice.cpp",
            DRV_BUILD / "storage/IOBlockStorageDevice.o",
            stor_inc,
            stor_flags,
            env_c,
            opt="-Oz",
        ),
        "IOBlockStorageDevice.cpp",
    )
    smmu_o = compile_one(
        cxx_rec,
        SRC_ROOT / "drivers/QcomAppsSmmu/QcomAppsSmmu.cpp",
        DRV_BUILD / "storage/QcomAppsSmmu.o",
        smmu_inc,
        stor_flags,
        env_c,
        opt="-O2",
    )
    ufs_tr_o = relocate_cstrings(
        compile_one(
            cxx_rec,
            SRC_ROOT / "drivers/QcomUfs/iokit/QcomUfsTransport.cpp",
            DRV_BUILD / "storage/QcomUfsTransport.o",
            ufs_inc,
            stor_flags,
            env_c,
            opt="-O2",
        ),
        "__ufs_str",
    )
    ufs_io_raw = compile_one(
        cxx_rec,
        SRC_ROOT / "drivers/QcomUfs/iokit/QcomUfsIOKit.cpp",
        DRV_BUILD / "storage/QcomUfsIOKit.o",
        ufs_inc,
        stor_flags,
        env_c,
        opt="-O2",
    )
    ufs_io_late = deferred_driver(ufs_io_raw, "QcomUfsIOKit.cpp")
    native_ufs_late = DRV_BUILD / "storage/NativeUfs.late.o"
    subprocess.run(
        [
            LLVM_OBJCOPY,
            "--redefine-sym=__GLOBAL__sub_I_QcomUfsIOKit.cpp=__GLOBAL__sub_I_NativeUfs.cpp",
            str(ufs_io_late),
            str(native_ufs_late),
        ],
        check=True,
    )
    ramblk_o = deferred_driver(
        compile_one(
            cxx_rec,
            SRC_ROOT / "unixnu/drivers/RamBlock/NativeRamBlock.cpp",
            DRV_BUILD / "storage/NativeRamBlock.o",
            stor_inc,
            stor_flags,
            env_c,
            opt="-Oz",
        ),
        "NativeRamBlock.cpp",
    )

    stor_objs: list[Path] = [ioblk_o, smmu_o, ufs_tr_o, native_ufs_late, ramblk_o]
    bsd_sources = {"BootWatchdogPolicy.c", "BootDiagExport.c"}
    stor_sources = [
        pkg_dir / "SourceStorage.cpp",
        pkg_dir / "SourceRootPolicies.cpp",
        pkg_dir / "SourceRootBinding.cpp",
        vroot_inc / "src/verified_root.c",
        vroot_inc / "adapters/xnu_crypto.c",
        INPUTS_DIR / "RootAnchor.c",
        pkg_dir / "BootWatchdogPolicy.c",
        pkg_dir / "BootReset.c",
        pkg_dir / "BootLog.c",
        INPUTS_DIR / "BootLogDefaults.c",
        pkg_dir / "BootProcessProbe.c",
        pkg_dir / "BootUiTraceProbe.c",
        pkg_dir / "BootProcessWorker.c",
        pkg_dir / "BootDiagExport.c",
        pkg_dir / "BootLatencyTrace.c",
        pkg_dir / "FatVolume.c",
        pkg_dir / "IpadosWeakDefaults.c",
        INPUTS_DIR / "Phase3aWeakDefaults.c",
    ]
    for src in stor_sources:
        rec = (bsd_rec if src.name in bsd_sources else c_rec) if src.suffix == ".c" else cxx_rec
        out_o = DRV_BUILD / "storage" / f"{src.stem}.o"
        stor_objs.append(compile_one(rec, src, out_o, stor_inc, stor_flags, env_c, opt="-Oz"))

    lib_storage = archive(DRV_BUILD / "libShengSourceStorage.a", stor_objs, env_ar)

    # 7. libQcomUsbLink.a & libQcomXnuUsbDebug.a
    qul_dir = SRC_ROOT / "drivers/QcomUsbLink"
    qul_inc = [
        f"-I{qul_dir}",
        f"-I{qul_dir / 'include'}",
        f"-I{qul_dir / 'kernel/core'}",
    ]
    qul_sources = [
        "kernel/core/qul_crc32c.c",
        "kernel/core/qul_lz4.c",
        "kernel/core/qul_ring.c",
        "kernel/core/qul_mux.c",
        "QulNt01Bridge.c",
    ]
    qul_objs = [
        compile_one(
            c_rec,
            qul_dir / rel,
            DRV_BUILD / "qud" / f"{Path(rel).stem}.o",
            qul_inc,
            ["-DQUL_EXTERNAL_LOCK=1"],
            env_c,
            opt="-Oz",
        )
        for rel in qul_sources
    ]
    lib_qul = archive(DRV_BUILD / "libQcomUsbLink.a", qul_objs, env_ar)

    qud_base = Path("/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/nt01-qud-desktop/qud")
    qud_inc = [
        f"-I{QUD_DIR / 'kernel'}",
        f"-I{QUD_DIR}",
        f"-I{qud_base / 'kernel'}",
        f"-I{qud_base / 'include'}",
        f"-I{qud_base}",
        f"-I{XNU_SRC / 'pexpert'}",
        *qul_inc,
    ]
    qud_common = [
        '-DQUD_SOC_HEADER="soc/Sm8650.h"',
        "-DQUD_ENABLE_SCREENSHOT=0",
        "-UXNU_SOCRATES_USB_LOG",
        "-UXNU_SOCRATES_FB_CAPTURE",
    ]
    qud_objs = [
        compile_one(
            c_rec,
            QUD_DIR / "usb/Dwc3.c",
            DRV_BUILD / "qud/Dwc3.o",
            qud_inc,
            [*qud_common, "-DSOC_USB_DEBUG_DWC3=1", "-DUSB_DEBUG_DWC3_VERBOSE=0"],
            env_c,
            opt="-Oz",
        ),
        compile_one(
            c_rec,
            QUD_DIR / "kernel/QcomXnuUsbDebug.c",
            DRV_BUILD / "qud/QcomXnuUsbDebug.o",
            qud_inc,
            [*qud_common, "-DSOC_USB_LOG_BUFFER_BYTES=131072"],
            env_c,
            opt="-Oz",
        ),
    ]
    lib_qud = DRV_BUILD / "libQcomXnuUsbDebug.a"
    shutil.copy2("/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/gpu-v6/.cache/qud-out/libQcomXnuUsbDebug.a", lib_qud)
    subprocess.run(["xcrun", "ar", "d", str(lib_qud), "Dwc3.o", "QcomXnuUsbDebug.o"], env=env_ar, check=False)
    subprocess.run(["xcrun", "ar", "r", str(lib_qud), *[str(o) for o in qud_objs]], env=env_ar, check=True)
    subprocess.run(["xcrun", "ranlib", str(lib_qud)], env=env_ar, check=True)

    # 8. Stage 3 Final Link
    print("=== [Stage 3/3] Linking mach.development.bcm2837.unstripped.noctf ===")
    filelist = [l.strip() for l in (OBJ_DIR / "link.filelist").read_text().splitlines() if l.strip()]
    filelist += [str(qms_o), str(pmgr_o)]
    relink_list = RELINK / "relink.filelist"
    relink_list.write_text("\n".join(filelist) + "\n")

    flags = shlex.split((OBJ_DIR / ".LDFLAGS").read_text().strip("\0\n "))
    sdkroot = str(ROOT / ".cache/fakeroot")
    crypto_a = ROOT / "build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a"
    pthread_a = ROOT / "build/libpthread-kernel/libpthread_kernel.a"
    out_macho = RELINK / "mach.development.bcm2837.unstripped.noctf"

    link_archives = [
        f"-L{sdkroot}/usr/local/lib/kernel",
        "-lfirehose_kernel",
        str(crypto_a),
        f"-Wl,-force_load,{pthread_a}",
        f"-Wl,-force_load,{lib_armdt}",
        f"-Wl,-force_load,{lib_armcpu}",
        f"-Wl,-force_load,{lib_desktop_gmu}",
        f"-Wl,-force_load,{lib_adreno}",
        f"-Wl,-force_load,{lib_display}",
        f"-Wl,-force_load,{lib_storage}",
        f"-Wl,-force_load,{lib_qud}",
        f"-Wl,-force_load,{lib_qul}",
        "-Wl,-segprot,__QCOM_EXEC,r-x,r-x",
    ]
    cmd = (
        flags[:-1]
        + [
            "-filelist",
            str(relink_list),
            "lastkerneldataconst.o",
            "lastkernelconstructor.o",
            "nonlto.o",
            "version.o",
            "-o",
            str(out_macho),
            flags[-1],
        ]
        + link_archives
    )
    link_log = RELINK / "link.log"
    with link_log.open("w") as logf:
        res = subprocess.run(cmd, cwd=OBJ_DIR, env=env_ar, stdout=logf, stderr=subprocess.STDOUT)
    if res.returncode != 0:
        print(f"FINAL LINK FAILED (rc={res.returncode}). Log tail:")
        print(link_log.read_text()[-4000:])
        raise SystemExit(1)

    # Verification
    nm_out = set(subprocess.check_output(["xcrun", "nm", "-g", "-j", str(out_macho)], text=True).splitlines())
    req_syms = [
        "_sheng_boot_watchdog_policy",
        "_PE_builtin_boot_args",
        "_boot_reset_bootloader",
        "_boot_reset_mark_bootloader",
        "_boot_reset_probe",
        "_boot_reset_wdt_stats",
        "_boot_log_panic_record",
        "_boot_log_panic_flush",
        "_native_ufs_source_create",
        "_qcom_apps_smmu_verify_stream_firmware",
        "_verified_root_key",
        "_qcom_extmem_early_setup",
        "_armcpu_spi_observe",
        "_nt01_cpu_topology_record",
        "_qul_bridge_init",
        "_qcom_usb_debug_init",
        "_nt01_bsd_observe",
        "_nt01_set_panic_ram",
        "_native_legacy_display_probe",
        "_native_offline_gpu_publish",
        "_sheng_pmgr_run",
        "_native_pmap_user_mappings",
    ]
    # Check _verified_root_key separately if local/static or global; verify all others strictly
    missing_syms = [s for s in req_syms if s not in nm_out]
    if missing_syms:
        # Fallback check without -g for _nt01_usb_link_write if named differently
        nm_all = subprocess.check_output(["xcrun", "nm", "-j", str(out_macho)], text=True).splitlines()
        missing_syms = [s for s in req_syms if s not in nm_all]
    print("Missing required symbols:", missing_syms)

    dis = subprocess.check_output(
        ["xcrun", "llvm-objdump", "-d", "--disassemble-symbols=_os_pcpu_ref_release", str(out_macho)],
        text=True,
    )
    print("=== _os_pcpu_ref_release disassembly ===")
    print("\n".join(dis.splitlines()[:25]))
    print("SHA256:", hashlib.sha256(out_macho.read_bytes()).hexdigest())
    print("OUTPUT:", out_macho, f"({out_macho.stat().st_size} bytes)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--clean-xnu", action="store_true")
    ap.add_argument("--skip-xnu-make", action="store_true")
    args = ap.parse_args()
    if not args.skip_xnu_make:
        run_stage1_xnu_make(clean=args.clean_xnu)
    run_stage2_and_3()


if __name__ == "__main__":
    main()
