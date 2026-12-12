#!/usr/bin/env python3
"""Reproducibly build NT01 (qvanise) kernel.macho 100% from nt01-ios/src/kernel + nt01-xnu tree on Mac."""
import argparse
import hashlib
import json
import os
import shlex
import shutil
import struct
import subprocess
from pathlib import Path


def rewrite_compile_cmd(template: list[str], src: Path, obj: Path, extra: list[str], opt: str = "-O2") -> list[str]:
    out: list[str] = []
    i = 0
    src_placeholder = None
    for idx, tok in enumerate(template):
        if tok in ("-xc++", "-x", "-c") and idx + 1 < len(template):
            pass
        if tok.endswith((".cpp", ".c")) and not tok.startswith("-"):
            src_placeholder = tok
            break
    while i < len(template):
        v = template[i]
        if src_placeholder and v == src_placeholder:
            out.append(str(src))
        elif v == "-o":
            out += ["-o", str(obj)]
            i += 1
        elif v in ("-MD", "-MP"):
            pass
        elif v in ("-MF", "-MJ", "-serialize-diagnostics"):
            i += 1
        elif v in ("-O0", "-O1", "-O2", "-O3", "-Os", "-Oz"):
            out.append(opt)
        else:
            out.append(v)
        i += 1
    return out + extra


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", default=str(Path(__file__).resolve().parents[1]), help="nt01-ios repo/worktree root")
    ap.add_argument("--inputs", type=Path, help="Lane-owned build inputs (default: build-inputs beside the output directory)")
    ap.add_argument("--out", required=True, help="Output build directory on Mac")
    ap.add_argument("--usb3", action="store_true", help="build the SuperSpeed-capable CDC transport")
    ap.add_argument("--usblink", action="store_true", help="build QcomUsbLink (libQcomUsbLink.a) universal 3-log & handoff driver")
    ap.add_argument("--wifi", action="store_true", help="build NT01 WCN7850 Wi-Fi 7 stack and native Apple80211 UserClient")
    ap.add_argument("--stk-als", action="store_true", help="retain the stock ALS driver and enable the qvanise board match")
    ap.add_argument("--xnu-obj", type=Path, default=None, help="override XNU DEVELOPMENT_ARM64_BCM2837 object directory")
    ap.add_argument("--xnu-src", type=Path, default=None, help="override XNU source directory (xnu-work)")
    ap.add_argument("--ipsw-build", default="24A446", choices=("24A446", "24B156"), help="target IPSW build for ABI bindings")
    ap.add_argument("--prelinked-kc", type=Path, help="override --prelinked kernelcache path passed to emit_prelink.py")
    ap.add_argument("--early-security-init", help="override --early-security-init bundle=va passed to emit_prelink.py")
    ap.add_argument("--root-anchor-c", type=Path, default=None, help="override RootAnchor.c (verified_root_key) compiled into libShengSourceStorage.a")
    ap.add_argument("--emit-prelink", type=Path, default=None, help="override emit_prelink.py script path")
    args = ap.parse_args()

    repo = Path(args.repo).resolve()
    ksrc = repo / "src" / "kernel"
    out = Path(args.out).resolve()
    relink = out / "relink"
    relink.mkdir(parents=True, exist_ok=True)

    inputs = (args.inputs or out.parent / "build-inputs").resolve()
    v6 = inputs / "gpu-v6"
    kimi = inputs / "smp8-telemetry-kimi"
    merge = inputs / "desktop-gpu-merge-dv1js0h6"
    core = kimi / "stage/core"
    tree = kimi / "stage/out/qvanise/ipados-27.0.1-24A446/qvanise/tree"
    default_xobj = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    default_xobj_parent = default_xobj.parent
    default_xsrc = tree / ".cache/xnu-work"
    xobj = args.xnu_obj.resolve() if args.xnu_obj else default_xobj
    xobj_parent = xobj.parent
    xnu_src = args.xnu_src.resolve() if args.xnu_src else default_xsrc
    old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")

    def remap_tok(tok: str) -> str:
        s = tok.replace(old_kimi_prefix, str(kimi))
        if xobj != default_xobj:
            s = s.replace(str(default_xobj), str(xobj)).replace(str(default_xobj_parent), str(xobj_parent))
        if xnu_src != default_xsrc:
            s = s.replace(str(default_xsrc), str(xnu_src))
        return s

    cwd = xobj / "iokit/DEVELOPMENT"
    sdk = "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS27.0.sdk"
    env_c = dict(os.environ, SDKROOT=sdk)
    env_ar = dict(os.environ, ZERO_AR_DATE="1")

    cxx_disp = [remap_tok(t) for t in json.loads((tree / "build/native-legacy-display/compile-command.json").read_text())]
    cxx_hid = [remap_tok(t) for t in json.loads((tree / "build/sheng-source-drivers/NativeHidInput.command.json").read_text())]
    cxx_ufs = [remap_tok(t) for t in json.loads((tree / "build/sheng-source-storage/NativeUfs.command.json").read_text())]
    c_wdp = [remap_tok(t) for t in json.loads((tree / "build/sheng-source-storage/BootWatchdogPolicy.command.json").read_text())]
    c_bootlog = [remap_tok(t) for t in json.loads((tree / "build/sheng-source-storage/BootLog.command.json").read_text())]
    c_bsd_txt = (xobj / "bsd/DEVELOPMENT/bsd_init.o.json").read_text().strip().rstrip(",")
    c_bsd = [remap_tok(t) for t in json.loads(c_bsd_txt)["arguments"]]
    c_bsd_cwd = Path(remap_tok(json.loads(c_bsd_txt)["directory"]))
    if not c_bsd_cwd.exists():
        c_bsd_cwd = xobj / "bsd/DEVELOPMENT"

    def compile_one(template: list[str], src: Path, obj: Path, extra: list[str], workdir: Path = cwd, opt: str = "-Oz") -> Path:
        cmd = rewrite_compile_cmd(template, src, obj, extra, opt=opt)
        res = subprocess.run(cmd, cwd=workdir, env=env_c, capture_output=True, text=True)
        if res.returncode != 0:
            print(f"FAILED compiling {src}: rc={res.returncode}\n{res.stderr[-3000:]}")
            raise SystemExit(1)
        return obj

    # 1. Compile all 11 GMU objects into desktop-gmu.a
    gmu_inc = [
        f"-I{ksrc}/adreno-nt01",
        f"-I{ksrc}/gmu",
        f"-I{ksrc}/gmu/clock",
        f"-I{ksrc}/gmu/firmware",
        f"-I{ksrc}/gmu/gfx",
        f"-I{ksrc}/gmu/gfx/command-buffer",
        f"-I{ksrc}/gmu/gfx/registry",
        f"-I{ksrc}/gmu/integration",
        f"-I{ksrc}/gmu/manager",
        f"-I{ksrc}/package",
        f"-I{ksrc}/wifi",
        f"-I{core}/drivers/Adreno740",
        f"-I{core}/kits/AdrenoFirmware",
        f"-I{core}/kits/AdrenoPM4",
        f"-I{core}/kits/ArmSmmu4K",
        f"-I{tree}/drivers/Adreno740",
        f"-I{tree}/kits/AdrenoFirmware",
        f"-I{tree}/kits/AdrenoPM4",
        f"-I{tree}/kits/ArmSmmu4K",
        f"-I{tree}/build/sheng-source-storage/headers/include",
        f"-I{tree}/kits/VerifiedRoot/include",
        f"-I{tree}/drivers/VirtioMmioBlock",
        f"-I{xnu_src}/osfmk",
        "-Wno-error",
    ]
    gmu_sources = [
        (ksrc / "gmu/clock/Nt01SdeResourceProbe.cpp", "-Oz"),
        # Keep the sensor build within the fixed kernel collection layout.
        (ksrc / "gmu/integration/Nt01DisplayCmdDb.cpp", "-Oz" if args.stk_als else "-O2"),
        (ksrc / "gmu/clock/Nt01GmuResources.cpp", "-Oz"),
        (ksrc / "gmu/firmware/Nt01GmuRelease.cpp", "-O2"),
        (ksrc / "gmu/firmware/Nt01GmuBuiltin.cpp", "-Oz"),
        (ksrc / "gmu/gfx/Nt01GfxStore.cpp", "-Oz"),
        (ksrc / "gmu/gfx/Nt01Scratch.cpp", "-Oz"),
        (ksrc / "gmu/gfx/registry/Nt01AllocRegistry.cpp", "-Oz"),
        (ksrc / "gmu/gfx/registry/Nt01AllocScratch.cpp", "-Oz"),
        (ksrc / "gmu/gfx/FourPagePool.cpp", "-Oz"),
        (ksrc / "gmu/gfx/command-buffer/Nt01GmuCommandBuffer.cpp", "-Oz"),
    ]
    gmu_objs = [compile_one(cxx_disp, s, relink / (s.stem + ".o"), gmu_inc, opt=opt) for s, opt in gmu_sources]
    desktop_gmu = relink / "desktop-gmu.a"
    if desktop_gmu.exists():
        desktop_gmu.unlink()
    subprocess.run(["ar", "rcs", str(desktop_gmu)] + [str(o) for o in gmu_objs], env=env_ar, check=True)
    subprocess.run(["ranlib", str(desktop_gmu)], env=env_ar, check=True, stderr=subprocess.DEVNULL)

    # 2. Compile Adreno740 & SMMU overrides into libAdreno740.a
    adreno_inc = [
        f"-I{ksrc}/adreno-nt01",
        f"-I{tree}/drivers/NativeAdreno",
        f"-I{tree}/drivers/Adreno740",
        f"-I{core}/drivers/Adreno740",
        f"-I{core}/kits/AdrenoFirmware",
        f"-I{tree}/kits/AdrenoFirmware",
        f"-I{tree}/kits/AdrenoPM4",
        f"-I{tree}/kits/ArmSmmu4K",
        f"-I{tree}/drivers/GopFramebuffer",
        f"-I{xnu_src}/osfmk",
        "-Wno-error",
    ]
    adreno_objs = [
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoPublish.cpp", relink / "NativeAdrenoPublish.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoGpuContext.cpp", relink / "NativeAdrenoGpuContext.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoSubmit.cpp", relink / "NativeAdrenoSubmit.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoSmmuService.cpp", relink / "NativeAdrenoSmmuService.o", adreno_inc, opt="-O2"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoMemory.cpp", relink / "NativeAdrenoMemory.o", adreno_inc, opt="-O2"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoVm.cpp", relink / "NativeAdrenoVm.o", adreno_inc, opt="-O2"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoCpu.cpp", relink / "NativeAdrenoCpu.o", adreno_inc, opt="-O2"),
        compile_one(
            c_bsd,
            ksrc / "adreno-nt01/ArmSmmu4KContext.c",
            relink / "ArmSmmu4KContext.kit.o",
            [f"-I{ksrc}/adreno-nt01", f"-I{tree}/kits/ArmSmmu4K", f"-I{xnu_src}/osfmk", "-Wno-error"],
            workdir=c_bsd_cwd,
            opt="-Oz",
        ),
    ]
    lib_adreno = relink / "libAdreno740.a"
    shutil.copy2(tree / "build/adreno740/libAdreno740.a", lib_adreno)
    subprocess.run(["ar", "r", str(lib_adreno)] + [str(o) for o in adreno_objs], env=env_ar, check=True)
    subprocess.run(["ranlib", str(lib_adreno)], env=env_ar, check=True, stderr=subprocess.DEVNULL)

    # 3. Compile NativeHidInput.o + deferred NativeHidInput.late.o
    hid_obj = compile_one(
        cxx_hid,
        ksrc / "drivers/ShengHidInput/NativeHidInput.cpp",
        relink / "NativeHidInput.o",
        ["-Wno-error"] + (["-DNT01_STK_ALS"] if args.stk_als else []),
        opt="-Oz",
    )
    def deferred_driver(obj: Path, initializer: str) -> Path:
        # The probe registers these classes explicitly once IOKit is ready.
        late = obj.with_suffix(".late.o")
        subprocess.run(
            ["/opt/homebrew/opt/llvm/bin/llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
             f"--globalize-symbol=__GLOBAL__sub_I_{initializer}", str(obj), str(late)],
            check=True,
        )
        return late

    hid_late = deferred_driver(hid_obj, "NativeHidInput.cpp")

    # 4. Compile TouchProbe / CpuFreqProbe / HidInputProbe + NativeHidInput.late.o -> libNativeLegacyDisplay.late.a
    disp_inc = [
        f"-I{ksrc}/package",
        f"-I{ksrc}/drivers/GopFramebuffer",
        f"-I{ksrc}/drivers/ShengNovatekTouch",
        f"-I{ksrc}/drivers/ShengHidInput",
        f"-I{tree}/drivers/QcomGeniSpi",
        "-Wno-error",
    ]
    if args.ipsw_build == "24B156":
        disp_inc.append("-DNT01_IPSW_24B156=1")
    nld_obj = compile_one(cxx_disp, ksrc / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp", relink / "NativeLegacyDisplay.o", disp_inc, opt="-Oz")
    aes_obj = compile_one(
        cxx_disp,
        ksrc / "drivers/SoftwareAES/NativeAES.cpp",
        relink / "NativeAES.o",
        ["-DNATIVE_AES_DARWIN26=1", f"-I{ksrc}/drivers/SoftwareAES", "-Wno-error"],
        opt="-Oz",
    )
    aes_late = deferred_driver(aes_obj, "NativeAES.cpp")
    aes_syms = set(subprocess.check_output(["xcrun", "nm", "-g", "-j", str(aes_late)], text=True).splitlines())
    required_aes_syms = {
        "__GLOBAL__sub_I_NativeAES.cpp",
        "_nt01_aes_dump",
        "_native_aes_nonce_key_uses",
        "_native_aes_bytes",
        "_native_aes_ticks",
        "__ZTV9NativeAES",
    }
    missing_aes = sorted(required_aes_syms - aes_syms)
    if missing_aes:
        raise SystemExit(f"NativeAES.late.o missing required symbols: {missing_aes}")
    aes_abi = json.loads((ksrc / f"scripts/software-aes-{args.ipsw_build}.json").read_text())
    expected_vtable_slots = len(aes_abi["slots"])
    nm_n = subprocess.check_output(["xcrun", "nm", "-n", str(aes_late)], text=True).splitlines()
    vtable_addrs = []
    for line in nm_n:
        parts = line.split()
        if len(parts) >= 3 and parts[2] in ("__ZTV9NativeAES", "__ZTVN9NativeAES9MetaClassE"):
            vtable_addrs.append((parts[2], int(parts[0], 16)))
    if len(vtable_addrs) != 2 or vtable_addrs[0][0] != "__ZTV9NativeAES" or (vtable_addrs[1][1] - vtable_addrs[0][1]) != (expected_vtable_slots + 3) * 8:
        raise SystemExit(f"NativeAES vtable slot count mismatch (expected {expected_vtable_slots} + 3 words): {vtable_addrs}")
    battery_obj = compile_one(cxx_disp, ksrc / "package/ShengBattery.cpp", relink / "ShengBattery.o", disp_inc, opt="-Oz")
    audio_svc_obj = compile_one(cxx_disp, ksrc / "package/ShengAudioService.cpp", relink / "ShengAudioService.o", disp_inc, opt="-Oz")
    cam_svc_obj = compile_one(cxx_disp, ksrc / "package/Nt01CameraService.cpp", relink / "Nt01CameraService.o", disp_inc, opt="-Oz")
    fw_bin = ksrc / "firmware/novatek/novatek_nt01_ts_fw.bin"
    fw_data = fw_bin.read_bytes()
    if len(fw_data) != 245760:
        raise ValueError(f"Unexpected NT01 touch firmware size: {len(fw_data)}")
    nvt_fw_c = relink / "NvtFirmware.c"
    nvt_fw_c.write_text(
        "/* Generated from novatek_nt01_ts_fw.bin; do not commit. */\n"
        "#include <stdint.h>\n"
        f"const uint32_t native_touch_firmware_size = {len(fw_data)}u;\n"
        f"const uint8_t native_touch_firmware[{len(fw_data)}] = {{{','.join(str(b) for b in fw_data)}}};\n"
    )
    def relocate_cstrings(obj: Path, sec_name: str = "__tlmm_str") -> Path:
        raw = obj.with_suffix(".raw.o")
        shutil.move(str(obj), str(raw))
        subprocess.run(
            ["xcrun", "ld", "-r", "-arch", "arm64e",
             "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", sec_name,
             "-o", str(obj), str(raw)],
            check=True,
        )
        return obj

    disp_objs = [
        *(compile_one(c_bsd, ksrc / f"package/{name}.c", relink / f"{name}.o",
                      disp_inc, workdir=c_bsd_cwd, opt="-Oz")
          for name in ("QcomGlink", "QcomQrtr", "ShengQrtr")),
        deferred_driver(nld_obj, "NativeLegacyDisplay.cpp"),
        aes_late,
        compile_one(c_bsd, ksrc / "package/ShengBattmgr.c", relink / "ShengBattmgr.o",
                    disp_inc + ["-DNT01_BATTMGR"], workdir=c_bsd_cwd, opt="-Oz"),
        deferred_driver(battery_obj, "ShengBattery.cpp"),
        compile_one(c_bsd, ksrc / "package/GeniI2c.c", relink / "GeniI2c.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(c_bsd, ksrc / "package/ShengAudioReach.c", relink / "ShengAudioReach.o",
                    disp_inc + ["-DNT01_AUDIO"], workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(c_bsd, ksrc / "package/Nt01Aw882xx.c", relink / "Nt01Aw882xx.o",
                    disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/AudioProbe.cpp", relink / "AudioProbe.o",
                    disp_inc + ["-DNT01_AUDIO"], opt="-Oz")),
        deferred_driver(audio_svc_obj, "ShengAudioService.cpp"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/AdspProbe.cpp", relink / "AdspProbe.o", disp_inc + ["-DNT01_MANAGED_ADSP"], opt="-Oz")),
        compile_one(c_bsd, nvt_fw_c, relink / "NvtFirmware.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(c_bsd, ksrc / "drivers/ShengNovatekTouch/NvtProtocol.c", relink / "NvtProtocol.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "drivers/ShengNovatekTouch/Nt01NvtContact.cpp", relink / "Nt01NvtContact.o", disp_inc, opt="-Oz"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/Nt01TlmmPdc.cpp", relink / "Nt01TlmmPdc.o", disp_inc, opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/TouchProbe.cpp", relink / "TouchProbe.o", disp_inc, opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/BluetoothProbe.cpp", relink / "BluetoothProbe.o",
                    disp_inc + [f"-I{ksrc}/drivers/QcaBluetooth/include", "-DNT01_BLUETOOTH"], opt="-Oz")),
        compile_one(c_bsd, ksrc / "package/Nt01CameraTables.c", relink / "Nt01CameraTables.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/ButtonProbe.cpp", relink / "ButtonProbe.o",
                    disp_inc + ["-DNT01_BUTTONS"], opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/ShengSleep.cpp", relink / "ShengSleep.o",
                    disp_inc + ["-DNT01_SLEEP"], opt="-Oz")),
        compile_one(cxx_disp, ksrc / "package/CpuFreqProbe.cpp", relink / "CpuFreqProbe.o", disp_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "package/HidInputProbe.cpp", relink / "HidInputProbe.o", disp_inc, opt="-Oz"),
        compile_one(
            cxx_disp,
            ksrc / "package/GpuPowerProbe.cpp",
            relink / "GpuPowerProbe.o",
            disp_inc
            + adreno_inc
            + [
                f"-I{tree / 'kits/Sm8550Platform' if (tree / 'kits/Sm8550Platform').exists() else Path(os.environ.get('VELO_SM8550_KITS_DIR', './kits/Sm8550Platform'))}",
                f"-I{ksrc}/Sm8550Platform",
            ],
            opt="-Oz",
        ),
        compile_one(cxx_disp, ksrc / "package/LegacyDisplayProbe.cpp", relink / "LegacyDisplayProbe.o", disp_inc + ["-DNT01_WITH_DESKTOP_GMU=1"], opt="-Oz"),
        hid_late,
    ]
    cam_raw = compile_one(cxx_disp, ksrc / "package/CameraProbe.cpp", relink / "CameraProbe.raw.o", disp_inc, opt="-Oz")
    cam_obj = relink / "CameraProbe.o"
    subprocess.run([
        "xcrun", "ld", "-r", "-arch", "arm64e",
        "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__cam_str",
        "-rename_section", "__TEXT", "__const", "__DATA_CONST", "__cam_const",
        "-o", str(cam_obj), str(cam_raw),
    ], check=True)
    disp_objs.append(cam_obj)
    disp_objs.append(deferred_driver(cam_svc_obj, "Nt01CameraService.cpp"))
    if args.wifi:
        unit = json.loads((xobj / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))
        wifi_base_cmd: list[str] = []
        it = iter(unit["arguments"])
        for val in it:
            if val == unit["file"]:
                wifi_base_cmd.append("__WIFI_SRC__")
            elif val == "-o":
                next(it)
                wifi_base_cmd.extend(["-o", "__WIFI_OBJ__"])
            elif val == "-Xclang":
                opt_arg = next(it)
                if not opt_arg.startswith("-W"):
                    wifi_base_cmd.extend([val, opt_arg])
            elif val == "-O2":
                wifi_base_cmd.append("-Oz")
            elif not val.startswith("-W"):
                wifi_base_cmd.append(val)
        wifi_base_cmd.extend(f"-I{p}" for p in (
            xnu_src / "osfmk",
            ksrc / "package",
            tree / "kits/Sm8550Platform",
            ksrc / "wifi/ath12k-include",
            ksrc / "wifi",
        ))
        probe_raw = relink / "WifiProbe.compiled.o"
        probe_obj = relink / "WifiProbe.o"
        probe_cmd = [str(ksrc / "package/WifiProbe.cpp") if x == "__WIFI_SRC__" else
                     str(probe_raw) if x == "__WIFI_OBJ__" else remap_tok(x) for x in wifi_base_cmd]
        wifi_cwd = Path(remap_tok(unit["directory"]))
        if not wifi_cwd.exists():
            wifi_cwd = xobj / "iokit/DEVELOPMENT"
        subprocess.run(probe_cmd, cwd=wifi_cwd, env=env_c, check=True)
        subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64e",
                        "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__wifi_str",
                        "-o", str(probe_obj), str(probe_raw)], check=True)

        net_raw = relink / "WifiNet.raw.o"
        net_mod = relink / "WifiNet.module.o"
        net_late = relink / "WifiNet.late.o"
        net_cmd = [str(ksrc / "package/WifiNet.cpp") if x == "__WIFI_SRC__" else
                   str(net_raw) if x == "__WIFI_OBJ__" else remap_tok(x) for x in wifi_base_cmd]
        subprocess.run(net_cmd, cwd=wifi_cwd, env=env_c, check=True)
        subprocess.run(["/opt/homebrew/opt/llvm/bin/llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                        "--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp", str(net_raw), str(net_mod)], check=True)
        subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64e",
                        "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__wifi_str",
                        "-o", str(net_late), str(net_mod)], check=True)

        ath_root = kimi / "stage/device/drivers/Ath12kWifi"
        if not ath_root.exists():
            ath_root = Path(os.environ.get("VELO_ATH12K_DIR", "./kernel/drivers/Ath12kWifi"))
        if not ath_root.exists():
            raise SystemExit(f"missing Ath12kWifi source tree at {ath_root}")
        reg_orig = ath_root / "deps/linux/drivers/net/wireless/ath/ath12k/reg.c"
        reg_bytes = reg_orig.read_bytes()
        expected_reg_sha = "edad390decb1916d90a83aa0ce50f34a1ef06095e9cc057342da2b9d4c5fc0ab"
        actual_reg_sha = hashlib.sha256(reg_bytes).hexdigest()
        if actual_reg_sha != expected_reg_sha:
            raise SystemExit(f"unexpected ath12k reg.c sha256: {actual_reg_sha}")

        old_ath_prefix = os.environ.get("VELO_LEGACY_ATH_PREFIX", "/opt/veloxnu/drivers/Ath12kWifi")
        old_ath_out = old_ath_prefix + "/out"
        ath_out = ath_root / "out"
        reg_stage = relink / "ath12k-reg"
        if reg_stage.exists():
            shutil.rmtree(reg_stage)
        reg_out = reg_stage / "out"
        for root_dir, dirs, files in os.walk(ath_out):
            rel_dir = Path(root_dir).relative_to(ath_out)
            dst_dir = reg_out / rel_dir
            dst_dir.mkdir(parents=True, exist_ok=True)
            for d in list(dirs):
                src_p = Path(root_dir) / d
                dst_p = dst_dir / d
                if src_p.is_symlink():
                    target = os.readlink(src_p)
                    if target.startswith(old_ath_prefix):
                        target = str(ath_root) + target[len(old_ath_prefix):]
                    dst_p.symlink_to(target)
                    dirs.remove(d)
            for f in files:
                src_p = Path(root_dir) / f
                dst_p = dst_dir / f
                if src_p.is_symlink():
                    target = os.readlink(src_p)
                    if target.startswith(old_ath_prefix):
                        target = str(ath_root) + target[len(old_ath_prefix):]
                    dst_p.symlink_to(target)
                else:
                    shutil.copy2(src_p, dst_p)

        reg_src = reg_out / "ath12k-src/reg.c"
        if reg_src.is_symlink() or reg_src.exists():
            reg_src.unlink()
        reg_src.write_bytes(reg_bytes)
        subprocess.run(
            ["patch", "-p1", "-f", "-i", str(ksrc / "patches/ath12k/regd-single-pdev-5ghz.patch")],
            cwd=reg_src.parent,
            check=True,
        )

        reg_cmd_tpl = json.loads((tree / "build/native-legacy-display/board/ath12k-wifi/ath12k_reg.command.json").read_text())
        reg_raw = reg_stage / "ath12k_reg.raw.o"
        reg_obj = relink / "ath12k_reg.o"
        reg_cmd: list[str] = []
        it = iter(reg_cmd_tpl)
        for tok in it:
            if tok in ("-MD", "-MP"):
                continue
            if tok == "-MF":
                next(it)
                continue
            if tok == "-o":
                next(it)
                reg_cmd.extend(["-o", str(reg_raw)])
                continue
            if tok.endswith("/ath12k-src/reg.c"):
                reg_cmd.append(str(reg_src))
                continue
            if tok.startswith(old_ath_out):
                tok = str(reg_out) + tok[len(old_ath_out):]
            elif tok.startswith(old_ath_prefix):
                tok = str(ath_root) + tok[len(old_ath_prefix):]
            reg_cmd.append(tok)
        subprocess.run(reg_cmd, cwd=tree, env=env_c, check=True)

        libc_keep = {"_memcmp", "_memcpy", "_memmove", "_memset", "_strlen", "_strcmp", "_strncmp", "_bzero"}
        raw_syms = subprocess.check_output(["xcrun", "nm", "-g", "-j", str(reg_raw)], text=True).splitlines()
        redef = reg_stage / "redefine.map"
        redef.write_text("".join(f"{s} _nwk_{s[1:]}\n" for s in raw_syms if s and s not in libc_keep and not s.startswith("_nwk_")))
        subprocess.run(
            ["/opt/homebrew/opt/llvm/bin/llvm-objcopy", f"--redefine-syms={redef}", str(reg_raw), str(reg_obj)],
            check=True,
        )
        prebuilt_syms = set(
            subprocess.check_output(
                ["xcrun", "nm", "-g", "-j", str(tree / "build/native-legacy-display/board/ath12k-wifi/ath12k_reg.o")],
                text=True,
            ).splitlines()
        )
        rebuilt_syms = set(subprocess.check_output(["xcrun", "nm", "-g", "-j", str(reg_obj)], text=True).splitlines())
        if rebuilt_syms != prebuilt_syms:
            raise SystemExit(
                f"ath12k_reg.o symbol mismatch: extra={sorted(rebuilt_syms - prebuilt_syms)} "
                f"missing={sorted(prebuilt_syms - rebuilt_syms)}"
            )

        disp_objs.extend([probe_obj, net_late, reg_obj])

    lib_disp = relink / "libNativeLegacyDisplay.late.a"
    shutil.copy2(tree / "build/native-legacy-display/libNativeLegacyDisplay.late.a", lib_disp)
    subprocess.run(["ar", "d", str(lib_disp), "NvtTouchCore.o", "NativeAES.late.o",
                    "AudioProbe.o", "ShengAudioReach.o", "GeniI2c.o", "ShengAudioService.late.o", "ShengCs35l43.o",
                    "BluetoothProbe.o", "QcomGlink.o", "QcomQrtr.o", "ShengQrtr.o", "GpuPowerProbe.o"],
                   env=env_ar, check=True)
    if args.wifi:
        subprocess.run(["ar", "d", str(lib_disp), "ath12k_reg.o"], env=env_ar, check=True)
    subprocess.run(["ar", "r", str(lib_disp)] + [str(o) for o in disp_objs], env=env_ar, check=True)
    subprocess.run(["ranlib", str(lib_disp)], env=env_ar, check=True, stderr=subprocess.DEVNULL)
    disp_members = subprocess.check_output(["ar", "t", str(lib_disp)], text=True).splitlines()
    for expected in ("NativeAES.late.o", "BluetoothProbe.o", "QcomGlink.o", "QcomQrtr.o", "ShengQrtr.o", "CameraProbe.o", "Nt01CameraTables.o", "Nt01CameraService.late.o"):
        if disp_members.count(expected) != 1:
            raise SystemExit(f"Expected exactly 1 {expected} in {lib_disp}, got {disp_members.count(expected)}")

    if args.ipsw_build != "24A446":
        va_map: dict[int, int] = {}
        slide = 0x1f000000000
        for prefix in ("legacy-display", "hid-device", "software-aes", "usb-xdci", "usb-xhci", "iogpu-accel"):
            ref_j = json.loads((ksrc / f"scripts/{prefix}-24A446.json").read_text())
            tgt_j = json.loads((ksrc / f"scripts/{prefix}-{args.ipsw_build}.json").read_text())
            slide = int(tgt_j["collection_slide"], 16)
            for (va_a, _), (va_b, _) in zip(ref_j.get("slots", []), tgt_j.get("slots", [])):
                a_i, b_i = int(va_a, 16), int(va_b, 16)
                if a_i in va_map and va_map[a_i] != b_i:
                    raise SystemExit(f"Conflicting ABI slot VA map {a_i:#x}: {va_map[a_i]:#x} vs {b_i:#x}")
                va_map[a_i] = b_i
            for sym, va_a in ref_j.get("bindings", {}).items():
                a_i, b_i = int(va_a, 16), int(tgt_j["bindings"][sym], 16)
                if a_i in va_map and va_map[a_i] != b_i:
                    raise SystemExit(f"Conflicting ABI binding VA map {sym} {a_i:#x}: {va_map[a_i]:#x} vs {b_i:#x}")
                va_map[a_i] = b_i

        def retarget_archive_addresses(archive: Path, members: list[str]) -> None:
            stage = relink / f"abi-{args.ipsw_build}-{archive.stem}"
            if stage.exists():
                shutil.rmtree(stage)
            stage.mkdir(parents=True)
            rebuilt: list[Path] = []
            for member in members:
                subprocess.run(["ar", "x", str(archive), member], cwd=stage, check=True)
                extracted = stage / member
                nm_lines = subprocess.check_output(["xcrun", "nm", "-g", str(extracted)], text=True).splitlines()
                asm_lines = []
                mapped_count = 0
                for line in nm_lines:
                    parts = line.split()
                    if len(parts) == 3 and parts[1] == "A":
                        old_slid = int(parts[0], 16)
                        if old_slid == 0:
                            continue
                        old_unslid = old_slid - slide
                        if old_unslid not in va_map:
                            raise SystemExit(f"Unmapped absolute symbol in {archive.name}({member}): {parts[2]} @ {old_unslid:#x}")
                        new_slid = va_map[old_unslid] + slide
                        asm_lines.append(f".globl {parts[2]}\n.set {parts[2]}, {new_slid:#x}\n")
                        mapped_count += 1
                if not mapped_count:
                    raise SystemExit(f"No absolute symbols found in {archive.name}({member})")
                asm_path = stage / (Path(member).stem + ".S")
                asm_path.write_text("".join(asm_lines))
                new_obj = stage / member
                new_obj.unlink()
                subprocess.run(
                    ["xcrun", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-c", str(asm_path), "-o", str(new_obj)],
                    env=env_c,
                    check=True,
                )
                rebuilt.append(new_obj)
                print(f"retargeted {archive.name}({member}): {mapped_count} absolute symbols -> {args.ipsw_build}")
            subprocess.run(["ar", "r", str(archive)] + [str(p) for p in rebuilt], env=env_ar, check=True)
            subprocess.run(["ranlib", str(archive)], env=env_ar, check=True, stderr=subprocess.DEVNULL)

        retarget_archive_addresses(lib_adreno, ["original-addresses.o"])
        retarget_archive_addresses(lib_disp, ["original-addresses.o", "hid-addresses.o", "aes-addresses.o", "usb-addresses.o"])

    # 4b. Compile QcomAppsSmmu + QcomUfs (Transport & IOKit at -O2) + BootWatchdogPolicy.c -> libShengSourceStorage.a
    smmu_inc = [f"-I{ksrc}/drivers/QcomAppsSmmu/include", "-Wno-error"]
    ufs_inc = [
        f"-I{ksrc}/drivers/QcomUfs/include",
        f"-I{ksrc}/drivers/QcomUfs/core",
        f"-I{ksrc}/drivers/QcomUfs/platform",
        f"-I{ksrc}/drivers/QcomUfs/iokit",
        f"-I{ksrc}/drivers/QcomAppsSmmu/include",
        "-Wno-error",
    ]
    if args.ipsw_build == "24B156":
        ufs_inc.append("-DNT01_IPSW_24B156=1")
    smmu_obj = compile_one(
        cxx_ufs,
        ksrc / "drivers/QcomAppsSmmu/QcomAppsSmmu.cpp",
        relink / "QcomAppsSmmu.o",
        smmu_inc,
        opt="-O2",
    )
    ufs_transport_obj = relocate_cstrings(
        compile_one(
            cxx_ufs,
            ksrc / "drivers/QcomUfs/iokit/QcomUfsTransport.cpp",
            relink / "QcomUfsTransport.o",
            ufs_inc,
            opt="-O2",
        ),
        "__ufs_str",
    )
    ufs_iokit_obj = compile_one(
        cxx_ufs,
        ksrc / "drivers/QcomUfs/iokit/QcomUfsIOKit.cpp",
        relink / "QcomUfsIOKit.o",
        ufs_inc,
        opt="-O2",
    )
    for mod_obj in (smmu_obj, ufs_transport_obj):
        secs = subprocess.check_output(["xcrun", "size", "-m", str(mod_obj)], text=True)
        if "__mod_init_func" in secs:
            raise SystemExit(f"Unexpected __mod_init_func section in {mod_obj}:\n{secs}")
    ufs_iokit_late = deferred_driver(ufs_iokit_obj, "QcomUfsIOKit.cpp")
    ufs_late = relink / "NativeUfs.late.o"
    subprocess.run(
        ["/opt/homebrew/opt/llvm/bin/llvm-objcopy",
         "--redefine-sym=__GLOBAL__sub_I_QcomUfsIOKit.cpp=__GLOBAL__sub_I_NativeUfs.cpp",
         str(ufs_iokit_late), str(ufs_late)],
        check=True,
    )
    wdp_obj = compile_one(
        c_wdp,
        ksrc / "package/BootWatchdogPolicy.c",
        relink / "BootWatchdogPolicy.o",
        ["-Wno-error"],
        workdir=c_bsd_cwd,
        opt="-Oz",
    )
    bootlog_obj = compile_one(
        c_bootlog,
        ksrc / "package/BootLog.c",
        relink / "BootLog.o",
        ["-Wno-error"],
        workdir=c_bsd_cwd,
        opt="-Oz",
    )
    lib_storage = relink / "libShengSourceStorage.a"
    shutil.copy2(tree / "build/sheng-source-storage/libShengSourceStorage.a", lib_storage)
    subprocess.run(["ar", "d", str(lib_storage), "NativeUfs.late.o"], env=env_ar, check=False)
    storage_objs = [str(smmu_obj), str(ufs_transport_obj), str(ufs_late), str(wdp_obj), str(bootlog_obj)]
    if args.root_anchor_c is not None:
        root_anchor_obj = compile_one(
            c_bootlog,
            args.root_anchor_c.resolve(),
            relink / "RootAnchor.o",
            ["-Wno-error"],
            workdir=c_bsd_cwd,
            opt="-Oz",
        )
        subprocess.run(["ar", "d", str(lib_storage), "RootAnchor.o"], env=env_ar, check=False)
        storage_objs.append(str(root_anchor_obj))
    subprocess.run(
        ["ar", "r", str(lib_storage), *storage_objs],
        env=env_ar,
        check=True,
    )
    subprocess.run(["ranlib", str(lib_storage)], env=env_ar, check=True, stderr=subprocess.DEVNULL)
    if args.root_anchor_c is not None:
        nm_anchor = subprocess.check_output(["xcrun", "nm", "-g", str(root_anchor_obj)], text=True)
        if "_verified_root_key" not in nm_anchor or b"VROOTKEY" not in root_anchor_obj.read_bytes():
            raise SystemExit(f"Replaced RootAnchor.o failed verified_root_key / VROOTKEY check: {nm_anchor}")
        print(f"replaced libShengSourceStorage.a(RootAnchor.o) from {args.root_anchor_c}")
    storage_syms = set(subprocess.check_output(["xcrun", "nm", "-g", "-j", str(lib_storage)], text=True).splitlines())
    required_storage_syms = {
        "__GLOBAL__sub_I_NativeUfs.cpp",
        "_native_ufs_source_create",
        "_native_ufs_stats_text",
        "_native_ufs_dpu_map",
        "_native_ufs_extra_fault",
        "_qcom_apps_smmu_verify_stream_firmware",
    }
    missing_storage = sorted(required_storage_syms - storage_syms)
    if missing_storage:
        raise SystemExit(f"libShengSourceStorage.a missing required symbols: {missing_storage}")

    # 5. Compile Nt01PmgrProvider.o & KernelConfigTables.o (-Oz to stay under __TEXT_EXEC prelink ceiling)
    pmgr_obj = relocate_cstrings(
        compile_one(cxx_disp, ksrc / "pmgr/Nt01PmgrProvider.cpp", relink / "Nt01PmgrProvider.o", disp_inc, opt="-Oz"),
        "__pmgr_str",
    )
    kcfg_obj = compile_one(cxx_disp, ksrc / "gmu/KernelConfigTables.cpp", relink / "KernelConfigTables.o", disp_inc, opt="-Oz")

    qud_build = v6 / ".cache/qud-out"
    qud_archive = qud_build / "libQcomXnuUsbDebug.a"
    if args.usb3:
        report = json.loads((qud_build / "build-report.json").read_text())
        cmd = next(list(c) for c in report["commands"] if any(x.endswith("/usb/Dwc3.c") for x in c))
        source_arg = cmd.index("-c") + 1
        upstream = Path(cmd[source_arg]).parent
        staging = relink / "qud"
        if staging.exists():
            shutil.rmtree(staging)
        for name in ("usb/Dwc3.c", "usb/Dwc3.h", "usb/Dwc3Regs.h", "kernel/QcomXnuUsbDebug.c", "kernel/QcomUsbControl.h"):
            data = (upstream.parent / name).read_bytes()
            if hashlib.sha256(data).hexdigest() != report["source_sha256"][name]:
                raise ValueError(f"QUD build report does not match {name}")
            dest = staging / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)
        shutil.copy2(ksrc / "package/Nt01UsbTouch.h", staging / "kernel/Nt01UsbTouch.h")
        shutil.copy2(ksrc / "package/Nt01UsbSnap.h", staging / "kernel/Nt01UsbSnap.h")
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/superspeed-cdc.patch")],
                       cwd=staging, check=True)
        subprocess.run(["patch", "-p1", "-l", "-i", str(ksrc / "patches/qud/usb-touch-ctl.patch")],
                       cwd=staging, check=True)
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/usb-log-ring.patch")],
                       cwd=staging, check=True)
        subprocess.run(["patch", "-p1", "-l", "-i", str(ksrc / "patches/qud/usb-snap-ctl.patch")],
                       cwd=staging, check=True)
        if args.usblink:
            subprocess.run(["patch", "-p1", "-l", "-i", str(ksrc / "patches/qud/qcom-usblink-bridge.patch")],
                           cwd=staging, check=True)
        tests = staging / "tests"
        tests.mkdir(exist_ok=True)
        shutil.copy2(upstream.parent / "tests/test_dwc3.c", tests)
        shutil.copy2(ksrc / "package/test-usb-snap.c", tests / "test-usb-snap.c")
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/superspeed-cdc-test.patch")],
                       cwd=staging, check=True)
        model = staging / "test_dwc3"
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-std=c11", "-I.", "usb/Dwc3.c",
                        "tests/test_dwc3.c", "-o", str(model)], cwd=staging, check=True)
        subprocess.run([str(model)], check=True)
        snap_test = staging / "test-usb-snap"
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I.", "-Ikernel", "tests/test-usb-snap.c", "-o", str(snap_test)],
                       cwd=staging, check=True)
        subprocess.run([str(snap_test)], check=True)
        objects = []
        for source in ("usb/Dwc3.c", "kernel/QcomXnuUsbDebug.c"):
            cmd = [remap_tok(c) for c in next(c for c in report["commands"] if any(x.endswith("/" + source) for x in c))]
            obj = relink / (Path(source).stem + ".o")
            c_idx = cmd.index("-c")
            cmd[c_idx + 1] = str(staging / source)
            cmd[cmd.index("-o") + 1] = str(obj)
            if source == "kernel/QcomXnuUsbDebug.c":
                # Keep the instrumented USB transport and sensors in the fixed
                # native executable range of the original kernel collection.
                cmd.extend(["-Oz", "-DSOC_USB_LOG_BUFFER_BYTES=131072"])
            cmd[c_idx:c_idx] = [f"-I{staging}/kernel", f"-I{staging}"]
            if source == "kernel/QcomXnuUsbDebug.c" and args.usblink:
                qul_dir = ksrc / "drivers/QcomUsbLink"
                cmd[c_idx:c_idx] = [
                    f"-I{qul_dir}",
                    f"-I{qul_dir}/include",
                    f"-I{qul_dir}/kernel/core",
                ]
            subprocess.run(cmd, cwd=c_bsd_cwd, env=env_c, check=True)
            objects.append(str(obj))
        qud_archive = relink / qud_archive.name
        shutil.copy2(qud_build / qud_archive.name, qud_archive)
        subprocess.run(["ar", "r", str(qud_archive), *objects], env=env_ar, check=True)
        subprocess.run(["ranlib", str(qud_archive)], env=env_ar, check=True)

    qul_archive = None
    if args.usblink:
        qul_dir = ksrc / "drivers/QcomUsbLink"
        qul_inc = [
            f"-I{qul_dir}",
            f"-I{qul_dir}/include",
            f"-I{qul_dir}/kernel/core",
            "-DQUL_EXTERNAL_LOCK=1",
            "-Wno-error",
        ]
        qul_sources = [
            "kernel/core/qul_crc32c.c",
            "kernel/core/qul_lz4.c",
            "kernel/core/qul_ring.c",
            "kernel/core/qul_mux.c",
            "QulNt01Bridge.c",
        ]
        qul_objs = [
            str(compile_one(c_bootlog, qul_dir / rel, relink / (Path(rel).stem + ".o"), qul_inc, workdir=c_bsd_cwd, opt="-Oz"))
            for rel in qul_sources
        ]
        qul_archive = relink / "libQcomUsbLink.a"
        if qul_archive.exists():
            qul_archive.unlink()
        subprocess.run(["ar", "rcs", str(qul_archive), *qul_objs], env=env_ar, check=True)
        subprocess.run(["ranlib", str(qul_archive)], env=env_ar, check=True)

    # 6. Link mach.development & prelink kernel.macho
    exec_obj = None
    iokit_obj = None
    if args.wifi:
        exec_src_orig = xnu_src / "bsd/kern/kern_exec.c"
        exec_src = relink / "kern_exec.c"
        shutil.copy2(exec_src_orig, exec_src)
        subprocess.run(["patch", "-p1", "-f", "-i", str(ksrc / "patches/xnu-12377/nt01-wifi/kern_exec.patch")],
                       cwd=relink, check=True)
        exec_txt = exec_src.read_text()
        svc_target = (
            "extern void nt01_desktop_event(unsigned, uint32_t, uint32_t, const char *);\n"
            "static __attribute__((minsize,noinline)) void nt01_service_exec(proc_t p)\n"
            "{\n"
            "\tpid_t pid = proc_getpid(p);\n"
            "\tif (pid <= 1) return;\n"
            "\tpid_t ppid = proc_ppid(p);\n"
            "\tif (!strcmp(p->p_name, \"backboardd\")) nt01_desktop_event(5, (uint32_t)pid, (uint32_t)ppid, NULL);\n"
            "\tif (!strcmp(p->p_name, \"SpringBoard\")) nt01_desktop_event(6, (uint32_t)pid, (uint32_t)ppid, NULL);\n"
            "}"
        )
        if exec_txt.count(svc_target) != 1:
            raise SystemExit(f"Unexpected kern_exec.c svc target count: {exec_txt.count(svc_target)}")
        svc_repl = (
            "extern void nt01_desktop_event(unsigned, uint32_t, uint32_t, const char *);\n"
            "extern void nt01_amx_register(void *, uint32_t);\n"
            "static __attribute__((minsize,noinline)) void nt01_service_exec(proc_t p)\n"
            "{\n"
            "\tpid_t pid = proc_getpid(p);\n"
            "\tif (pid <= 1) return;\n"
            "\tpid_t ppid = proc_ppid(p);\n"
            "\tif (!strcmp(p->p_name, \"backboardd\")) nt01_desktop_event(5, (uint32_t)pid, (uint32_t)ppid, NULL);\n"
            "\tif (!strcmp(p->p_name, \"SpringBoard\")) nt01_desktop_event(6, (uint32_t)pid, (uint32_t)ppid, NULL);\n"
            "\tif (!strcmp(p->p_name, \"audiomxd\")) nt01_amx_register((void *)proc_task(p), (uint32_t)pid);\n"
            "}"
        )
        exec_txt = exec_txt.replace(svc_target, svc_repl, 1)
        amx_target = (
            "\t/* Use excpath, which contains the copyin-ed exec path */\n"
            "\tDTRACE_PROC1(exec, uintptr_t, excpath);\n"
        )
        if exec_txt.count(amx_target) != 1:
            raise SystemExit(f"Unexpected kern_exec.c audiomxd gate target count: {exec_txt.count(amx_target)}")
        amx_repl = amx_target + (
            "\tif (excpath && strcmp(excpath, \"/usr/libexec/audiomxd\") == 0) {\n"
            "\t\tunsigned no_amx = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"nt01-no-audiomxd\", &no_amx, sizeof(no_amx)) && no_amx) {\n"
            "\t\t\terror = ENOENT;\n"
            "\t\t\tgoto bad_notrans;\n"
            "\t\t}\n"
            "\t}\n"
        )
        exec_src.write_text(exec_txt.replace(amx_target, amx_repl, 1))
        exec_entry = json.loads((xobj / "bsd/DEVELOPMENT/kern_exec.o.json").read_text().strip().rstrip(","))
        exec_obj = relink / "kern_exec.o"
        exec_cmd = [remap_tok(x) for x in exec_entry["arguments"]]
        if args.ipsw_build == "24B156":
            owner_hdr_24b = relink / "owner-data-volume-24B156.h"
            owner_hdr_24b.write_text(
                '#define XNU_OWNER_DATA_VOLUME_UUID "0ACAFF7C-30C5-4F79-99AC-D324BF9FEEF8"\n'
                '#define XNU_OWNER_CACHE_VOLUME_UUID "A3C68347-F1AD-4BF6-A519-45D60E6466F3"\n'
                '#define XNU_OWNER_ROOT_VOLUME_UUID "B2699B82-5727-43D2-A1F3-B1E5FF359056"\n'
            )
            owner_hits = [i for i, tok in enumerate(exec_cmd) if tok.endswith("/owner-data-volume.h")]
            if len(owner_hits) != 1:
                raise SystemExit(f"Expected 1 owner-data-volume.h in kern_exec args, found {len(owner_hits)}")
            exec_cmd[owner_hits[0]] = str(owner_hdr_24b)
        exec_cmd[exec_entry["arguments"].index(exec_entry["file"])] = str(exec_src)
        exec_cmd[exec_cmd.index("-o") + 1] = str(exec_obj)
        exec_cmd = ["-Oz" if a == "-O2" else a for a in exec_cmd]
        exec_cmd.extend(["-I", str(ksrc / "wifi"), "-I", str(xnu_src / "bsd/kern")])
        exec_cwd = Path(remap_tok(exec_entry["directory"]))
        if not exec_cwd.exists():
            exec_cwd = xobj / "bsd/DEVELOPMENT"
        subprocess.run(exec_cmd, cwd=exec_cwd, env=env_c, check=True)

        iokit_orig_obj = xobj / "iokit/DEVELOPMENT/IOUserClient.cpo"
        iokit_entry = json.loads(iokit_orig_obj.with_suffix(".cpo.json").read_text().strip().rstrip(","))
        iokit_src_orig = Path(remap_tok(iokit_entry["file"]))
        iokit_src = relink / "IOUserClient.cpp"
        shutil.copy2(iokit_src_orig, iokit_src)
        subprocess.run(["patch", "-p1", "-f", "-i", str(ksrc / "patches/xnu-12377/nt01-wifi/IOUserClient.patch")],
                       cwd=relink, check=True)
        iokit_obj = relink / "IOUserClient.cpo"
        iokit_cmd = [remap_tok(x) for x in iokit_entry["arguments"]]
        iokit_cmd[iokit_entry["arguments"].index(iokit_entry["file"])] = str(iokit_src)
        iokit_cmd[iokit_cmd.index("-o") + 1] = str(iokit_obj)
        iokit_cmd.extend(["-I", str(iokit_src_orig.parent)])
        iokit_cwd = Path(remap_tok(iokit_entry["directory"]))
        if not iokit_cwd.exists():
            iokit_cwd = xobj / "iokit/DEVELOPMENT"
        subprocess.run(iokit_cmd, cwd=iokit_cwd, env=env_c, check=True)

    # 6b. Stage and compile XNU boot-perf units (cs-lazy + static_if built-in args)
    perf_patch_dir = ksrc / "patches/xnu-12377/nt01-boot-perf"
    xnu_perf_objs: dict[str, Path] = {}
    if perf_patch_dir.is_dir():
        xnu_stage = relink / "xnu-perf"
        if xnu_stage.exists():
            shutil.rmtree(xnu_stage)
        stage_files = [
            "bsd/kern/ubc_subr.c",
            "bsd/kern/mach_loader.c",
            "bsd/kern/kern_memorystatus.c",
            "bsd/kern/posix_sem.c",
            "bsd/sys/ubc_internal.h",
            "bsd/miscfs/bindfs/bind_vfsops.c",
            "bsd/miscfs/bindfs/bindfs.h",
            "osfmk/vm/vm_fault.c",
            "osfmk/vm/vm_object.c",
            "osfmk/vm/vm_object_xnu.h",
            "osfmk/vm/vm_protos.h",
            "osfmk/kern/static_if_common.c",
        ]
        for rel in stage_files:
            dst_f = xnu_stage / rel
            dst_f.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(xnu_src / rel, dst_f)
        for pname in (
            "cshash-native4k-stats.patch",
            "cshash-native4k-parallel.patch",
            "cshash-native4k-lazy.patch",
            "memwired-cs-lazy-page-chunks.patch",
            "kperf-static-if-builtin-args.patch",
            "nt01-jetsam-floor.patch",
        ):
            ppath = perf_patch_dir / pname
            if ppath.exists():
                subprocess.run(["patch", "-p1", "-N", "--fuzz=0", "-i", str(ppath)], cwd=xnu_stage, check=True)
        bindfs_patch = ksrc / "patches/xnu-12377/nt01-perf/bindfs-persistent-volume.patch"
        if bindfs_patch.exists():
            subprocess.run(["patch", "-p1", "-N", "--fuzz=0", "-i", str(bindfs_patch)], cwd=xnu_stage, check=True)
        posix_sem_patch = ksrc / "patches/xnu-12377/nt01-perf/posix-sem-lsd-warm-boot.patch"
        if posix_sem_patch.exists():
            subprocess.run(["patch", "-p1", "-N", "--fuzz=0", "-i", str(posix_sem_patch)], cwd=xnu_stage, check=True)

        ubc_staged = xnu_stage / "bsd/kern/ubc_subr.c"
        if ubc_staged.exists():
            ubc_txt = ubc_staged.read_text()
            csr_hdr_target = (
                "boolean_t\n"
                "cs_validate_range(\n"
                "\tstruct vnode    *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tvm_size_t               dsize,\n"
                "\tunsigned                *tainted)"
            )
            csr_hdr_repl = (
                "volatile uint64_t nt01_csr_calls = 0;\n"
                "volatile uint64_t nt01_csr_ticks = 0;\n\n"
                "static inline boolean_t\n"
                "nt01_cs_validate_range_impl(\n"
                "\tstruct vnode    *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tvm_size_t               dsize,\n"
                "\tunsigned                *tainted)"
            )
            csr_tail_target = (
                "\t\toffset_in_range += bytes_processed;\n"
                "\t}\n\n"
                "\treturn all_subranges_validated;\n"
                "}\n\n"
                "void\n"
                "cs_validate_page("
            )
            csr_tail_repl = (
                "\t\toffset_in_range += bytes_processed;\n"
                "\t}\n\n"
                "\treturn all_subranges_validated;\n"
                "}\n\n"
                "boolean_t\n"
                "cs_validate_range(\n"
                "\tstruct vnode    *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tvm_size_t               dsize,\n"
                "\tunsigned                *tainted)\n"
                "{\n"
                "\tconst uint64_t t0 = mach_absolute_time();\n"
                "\tconst boolean_t ok = nt01_cs_validate_range_impl(vp, pager, page_offset, data, dsize, tainted);\n"
                "\tconst uint64_t dt = mach_absolute_time() - t0;\n"
                "\tos_atomic_inc(&nt01_csr_calls, relaxed);\n"
                "\tos_atomic_add(&nt01_csr_ticks, dt, relaxed);\n"
                "\treturn ok;\n"
                "}\n\n"
                "void\n"
                "cs_validate_page("
            )
            if ubc_txt.count(csr_hdr_target) != 1 or ubc_txt.count(csr_tail_target) != 1:
                raise SystemExit(
                    f"Unexpected ubc_subr.c cs_validate_range target counts: "
                    f"hdr={ubc_txt.count(csr_hdr_target)} tail={ubc_txt.count(csr_tail_target)}"
                )
            ubc_txt = ubc_txt.replace(csr_hdr_target, csr_hdr_repl, 1).replace(csr_tail_target, csr_tail_repl, 1)
            cs_hdr_target = (
                "void\n"
                "cs_validate_page(\n"
                "\tstruct vnode            *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tint                     *validated_p,\n"
                "\tint                     *tainted_p,\n"
                "\tint                     *nx_p)"
            )
            cs_hdr_repl = (
                "volatile uint64_t nt01_cs_val_calls = 0;\n"
                "volatile uint64_t nt01_cs_val_ticks = 0;\n\n"
                "static inline void\n"
                "nt01_cs_validate_page_impl(\n"
                "\tstruct vnode            *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tint                     *validated_p,\n"
                "\tint                     *tainted_p,\n"
                "\tint                     *nx_p)"
            )
            cs_tail_target = (
                "\t\t/* go to next 4k chunk */\n"
                "\t\toffset_in_page += FOURK_PAGE_SIZE;\n"
                "\t}\n\n"
                "\treturn;\n"
                "}\n\n"
                "int\n"
                "ubc_cs_getcdhash("
            )
            cs_tail_repl = (
                "\t\t/* go to next 4k chunk */\n"
                "\t\toffset_in_page += FOURK_PAGE_SIZE;\n"
                "\t}\n\n"
                "\treturn;\n"
                "}\n\n"
                "void\n"
                "cs_validate_page(\n"
                "\tstruct vnode            *vp,\n"
                "\tmemory_object_t         pager,\n"
                "\tmemory_object_offset_t  page_offset,\n"
                "\tconst void              *data,\n"
                "\tint                     *validated_p,\n"
                "\tint                     *tainted_p,\n"
                "\tint                     *nx_p)\n"
                "{\n"
                "\tconst uint64_t t0 = mach_absolute_time();\n"
                "\tnt01_cs_validate_page_impl(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);\n"
                "\tconst uint64_t dt = mach_absolute_time() - t0;\n"
                "\tos_atomic_inc(&nt01_cs_val_calls, relaxed);\n"
                "\tos_atomic_add(&nt01_cs_val_ticks, dt, relaxed);\n"
                "}\n\n"
                "int\n"
                "ubc_cs_getcdhash("
            )
            if ubc_txt.count(cs_hdr_target) != 1 or ubc_txt.count(cs_tail_target) != 1:
                raise SystemExit(
                    f"Unexpected ubc_subr.c cs_validate_page target counts: "
                    f"hdr={ubc_txt.count(cs_hdr_target)} tail={ubc_txt.count(cs_tail_target)}"
                )
            ubc_txt = ubc_txt.replace(cs_hdr_target, cs_hdr_repl, 1).replace(cs_tail_target, cs_tail_repl, 1)
            ubc_staged.write_text(ubc_txt)

        vmf_staged = xnu_stage / "osfmk/vm/vm_fault.c"
        if vmf_staged.exists():
            vmf_txt = vmf_staged.read_text()
            vmf_target = (
                "kern_return_t\n"
                "vm_fault(\n"
                "\tvm_map_t        map,\n"
                "\tvm_map_offset_t vaddr,\n"
                "\tvm_prot_t       fault_type,\n"
                "\tboolean_t       change_wiring,\n"
                "\tvm_tag_t        wire_tag,               /* if wiring must pass tag != VM_KERN_MEMORY_NONE */\n"
                "\tint             interruptible,\n"
                "\tpmap_t          caller_pmap,\n"
                "\tvm_map_offset_t caller_pmap_addr)\n"
                "{\n"
                "\tstruct vm_object_fault_info fault_info = {\n"
                "\t\t.interruptible = interruptible,\n"
                "\t\t.fi_change_wiring = change_wiring,\n"
                "\t};\n\n"
                "\treturn vm_fault_internal(map, vaddr, fault_type, wire_tag,\n"
                "\t           caller_pmap, caller_pmap_addr,\n"
                "\t           NULL, &fault_info, NULL);\n"
                "}"
            )
            vmf_repl = (
                "extern uint64_t mach_absolute_time(void);\n"
                "volatile uint64_t nt01_vmf_calls = 0;\n"
                "volatile uint64_t nt01_vmf_ticks = 0;\n\n"
                "kern_return_t\n"
                "vm_fault(\n"
                "\tvm_map_t        map,\n"
                "\tvm_map_offset_t vaddr,\n"
                "\tvm_prot_t       fault_type,\n"
                "\tboolean_t       change_wiring,\n"
                "\tvm_tag_t        wire_tag,               /* if wiring must pass tag != VM_KERN_MEMORY_NONE */\n"
                "\tint             interruptible,\n"
                "\tpmap_t          caller_pmap,\n"
                "\tvm_map_offset_t caller_pmap_addr)\n"
                "{\n"
                "\tstruct vm_object_fault_info fault_info = {\n"
                "\t\t.interruptible = interruptible,\n"
                "\t\t.fi_change_wiring = change_wiring,\n"
                "\t};\n\n"
                "\tconst uint64_t _t0 = mach_absolute_time();\n"
                "\tconst kern_return_t _kr = vm_fault_internal(map, vaddr, fault_type, wire_tag,\n"
                "\t           caller_pmap, caller_pmap_addr,\n"
                "\t           NULL, &fault_info, NULL);\n"
                "\tconst uint64_t _dt = mach_absolute_time() - _t0;\n"
                "\t__atomic_fetch_add(&nt01_vmf_calls, 1ULL, __ATOMIC_RELAXED);\n"
                "\t__atomic_fetch_add(&nt01_vmf_ticks, _dt, __ATOMIC_RELAXED);\n"
                "\treturn _kr;\n"
                "}"
            )
            if vmf_txt.count(vmf_target) != 1:
                raise SystemExit(f"Unexpected vm_fault.c target count: {vmf_txt.count(vmf_target)}")
            vmf_staged.write_text(vmf_txt.replace(vmf_target, vmf_repl, 1))

        vmo_staged = xnu_stage / "osfmk/vm/vm_object.c"
        if vmo_staged.exists():
            vmo_txt = vmo_staged.read_text()
            vmo_tunable_target = "unsigned int preheat_min_bytes = (1024 * 32);\n"
            vmo_tunable_repl = (
                "unsigned int preheat_min_bytes = (1024 * 32);\n"
                'TUNABLE(uint32_t, nt01_small_pagein_max, "nt01-small-pagein", 131072);\n'
                'TUNABLE(uint32_t, nt01_preheat_min, "nt01-preheat-min", 131072);\n'
            )
            if vmo_txt.count(vmo_tunable_target) != 1:
                raise SystemExit(f"Unexpected vm_object.c tunable target count: {vmo_txt.count(vmo_tunable_target)}")
            vmo_txt = vmo_txt.replace(vmo_tunable_target, vmo_tunable_repl, 1)

            vmo_minph_target = "\tmin_ph_size = round_page(preheat_min_bytes);\n"
            vmo_minph_repl = "\tmin_ph_size = round_page(nt01_preheat_min ? nt01_preheat_min : preheat_min_bytes);\n"
            if vmo_txt.count(vmo_minph_target) != 1:
                raise SystemExit(f"Unexpected vm_object.c min_ph target count: {vmo_txt.count(vmo_minph_target)}")
            vmo_txt = vmo_txt.replace(vmo_minph_target, vmo_minph_repl, 1)

            vmo_cluster_target = (
                "\tcase VM_BEHAVIOR_DEFAULT:\n"
                "\t\tif (object->internal && fault_info->user_tag == VM_MEMORY_STACK) {\n"
                "\t\t\tgoto out;\n"
                "\t\t}\n\n"
                "\t\tif (sequential_run >= (3 * PAGE_SIZE)) {\n"
            )
            vmo_cluster_repl = (
                "\tcase VM_BEHAVIOR_DEFAULT:\n"
                "\t\tif (object->internal && fault_info->user_tag == VM_MEMORY_STACK) {\n"
                "\t\t\tgoto out;\n"
                "\t\t}\n\n"
                "\t\tif (!object->internal && nt01_small_pagein_max > min_ph_size &&\n"
                "\t\t    object_size > min_ph_size && object_size <= (vm_object_offset_t)nt01_small_pagein_max) {\n"
                "\t\t\tpre_heat_size = (vm_size_t)object_size;\n"
                "\t\t\tbreak;\n"
                "\t\t}\n\n"
                "\t\tif (sequential_run >= (3 * PAGE_SIZE)) {\n"
            )
            if vmo_txt.count(vmo_cluster_target) != 1:
                raise SystemExit(f"Unexpected vm_object.c cluster target count: {vmo_txt.count(vmo_cluster_target)}")
            vmo_staged.write_text(vmo_txt.replace(vmo_cluster_target, vmo_cluster_repl, 1))

        old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")
        perf_units = [
            ("bsd/kern/ubc_subr.c", xobj / "bsd/DEVELOPMENT/ubc_subr.o.json", True),
            ("bsd/kern/mach_loader.c", xobj / "bsd/DEVELOPMENT/mach_loader.o.json", True),
            ("bsd/kern/kern_memorystatus.c", xobj / "bsd/DEVELOPMENT/kern_memorystatus.o.json", True),
            ("bsd/kern/posix_sem.c", xobj / "bsd/DEVELOPMENT/posix_sem.o.json", True),
            ("bsd/miscfs/bindfs/bind_vfsops.c", xobj / "bsd/DEVELOPMENT/bind_vfsops.o.json", False),
            ("osfmk/vm/vm_fault.c", xobj / "osfmk/DEVELOPMENT/vm_fault.o.json", False),
            ("osfmk/vm/vm_object.c", xobj / "osfmk/DEVELOPMENT/vm_object.o.json", False),
            ("osfmk/kern/static_if_common.c", xobj / "osfmk/DEVELOPMENT/static_if_common.o.json", False),
        ]
        for rel, jpath, add_bsd_kern_inc in perf_units:
            meta = json.loads(jpath.read_text().strip().rstrip(","))
            raw_cmd = list(meta["arguments"])
            out_o = relink / (Path(rel).stem + ".o")
            raw_cmd[raw_cmd.index(meta["file"])] = str(xnu_stage / rel)
            raw_cmd[raw_cmd.index("-o") + 1] = str(out_o)
            clean: list[str] = []
            it = iter(raw_cmd)
            for tok in it:
                if tok in ("-MD", "-MP"):
                    continue
                if tok in ("-MF", "-MJ", "-serialize-diagnostics"):
                    next(it)
                    continue
                if tok == "-O2":
                    tok = "-Oz"
                else:
                    tok = remap_tok(tok)
                clean.append(tok)
            first_inc = next((idx for idx, a in enumerate(clean) if a.startswith("-I")), len(clean))
            inj = [f"-I{xnu_stage / 'bsd'}", f"-I{xnu_stage / 'osfmk'}"]
            if add_bsd_kern_inc:
                inj.append(f"-I{xnu_src / 'bsd/kern'}")
            inj.append("-Wno-error")
            final_cmd = clean[:first_inc] + inj + clean[first_inc:]
            res = subprocess.run(final_cmd, cwd=jpath.parent, env=env_c, capture_output=True, text=True)
            if res.returncode != 0:
                print(f"FAILED compiling {rel}: rc={res.returncode}\n{res.stderr[-3000:]}")
                raise SystemExit(1)
            xnu_perf_objs[out_o.name] = out_o

    # 6c. Reduce _nt01_gmu_start_thread wait from 15.0s (300*50ms) to 0.5s (10*50ms); real readiness polling is in GpuCxPower.inc (NT01_GMU_GATE)
    if args.xnu_obj is None:
        bsd_init_orig = v6 / "xnu-objs/bsd__kern__bsd_init.o"
        bsd_init_patched = relink / "bsd__kern__bsd_init.o"
        bsd_raw = bytearray(bsd_init_orig.read_bytes())
        nm_lines = subprocess.check_output(["xcrun", "nm", str(bsd_init_orig)], text=True).splitlines()
        gmu_sym_addr = None
        for line in nm_lines:
            parts = line.split()
            if len(parts) >= 3 and parts[2] == "_nt01_gmu_start_thread":
                gmu_sym_addr = int(parts[0], 16)
                break
        if gmu_sym_addr is None:
            raise SystemExit("Missing _nt01_gmu_start_thread in bsd__kern__bsd_init.o")
        magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", bsd_raw, 0)
        if magic != 0xfeedfacf:
            raise SystemExit(f"Unexpected Mach-O magic in {bsd_init_orig}: {magic:#x}")
        off = 32
        text_addr = text_fileoff = None
        for _ in range(ncmds):
            cmd_id, cmd_sz = struct.unpack_from("<II", bsd_raw, off)
            if cmd_id == 0x19:  # LC_SEGMENT_64
                nsects = struct.unpack_from("<I", bsd_raw, off + 64)[0]
                soff = off + 72
                for _ in range(nsects):
                    sname, segname, saddr, _, sfileoff = struct.unpack_from("<16s16sQQI", bsd_raw, soff)
                    if sname.rstrip(b"\x00") == b"__text" and segname.rstrip(b"\x00") == b"__TEXT":
                        text_addr, text_fileoff = saddr, sfileoff
                        break
                    soff += 80
            off += cmd_sz
        if text_addr is None or text_fileoff is None:
            raise SystemExit("Missing __TEXT,__text in bsd__kern__bsd_init.o")
        patch_off = text_fileoff + (gmu_sym_addr - text_addr) + 0x18
        old_insn = struct.unpack_from("<I", bsd_raw, patch_off)[0]
        if old_insn != 0x52802594:  # mov w20, #300
            raise SystemExit(f"Unexpected insn at _nt01_gmu_start_thread+0x18: {old_insn:#010x}")
        struct.pack_into("<I", bsd_raw, patch_off, 0x52800154)  # mov w20, #10 (0.5s)
        bsd_init_patched.write_bytes(bytes(bsd_raw))
        xnu_perf_objs["bsd__kern__bsd_init.o"] = bsd_init_patched

    # 6d. Stage and compile compressed boot-args codec + early boot/sysctl hooks
    zba_patch_dir = ksrc / "patches/xnu-12377/nt01-bootargs"
    if zba_patch_dir.is_dir():
        zba_stage = relink / "xnu-bootargs"
        if zba_stage.exists():
            shutil.rmtree(zba_stage)
        for rel in (
            "osfmk/arm/arm_init.c",
            "pexpert/arm/pe_bootargs.c",
            "bsd/kern/kern_sysctl.c",
        ):
            dst_f = zba_stage / rel
            dst_f.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(xnu_src / rel, dst_f)
        for pname in ("arm_init.patch", "pe_bootargs.patch", "kern_sysctl.patch"):
            ppath = zba_patch_dir / pname
            subprocess.run(["patch", "-p1", "-N", "--fuzz=0", "-i", str(ppath)], cwd=zba_stage, check=True)

        def compile_xnu_json(jpath: Path, src_f: Path, out_o: Path, extra_flags: list[str]) -> Path:
            meta = json.loads(jpath.read_text().strip().rstrip(","))
            raw_cmd = list(meta["arguments"])
            raw_cmd[raw_cmd.index(meta["file"])] = str(src_f)
            raw_cmd[raw_cmd.index("-o") + 1] = str(out_o)
            clean: list[str] = []
            it = iter(raw_cmd)
            for tok in it:
                if tok in ("-MD", "-MP"):
                    continue
                if tok in ("-MF", "-MJ", "-serialize-diagnostics"):
                    next(it)
                    continue
                if tok == "-O2":
                    tok = "-Oz"
                else:
                    tok = remap_tok(tok)
                clean.append(tok)
            first_inc = next((idx for idx, a in enumerate(clean) if a.startswith("-I")), len(clean))
            final_cmd = clean[:first_inc] + extra_flags + ["-Wno-error"] + clean[first_inc:]
            res = subprocess.run(final_cmd, cwd=jpath.parent, env=env_c, capture_output=True, text=True)
            if res.returncode != 0:
                print(f"FAILED compiling {src_f}: rc={res.returncode}\n{res.stderr[-3000:]}")
                raise SystemExit(1)
            return out_o

        zba_inc = ["-DNT01_XNU_KERNEL=1", f"-I{ksrc}/package"]
        codec_obj = compile_xnu_json(
            xobj / "pexpert/DEVELOPMENT/pe_bootargs.o.json",
            ksrc / "package/Nt01BootArgsCodec.c",
            relink / "Nt01BootArgsCodec.o",
            zba_inc,
        )
        pe_ba_obj = compile_xnu_json(
            xobj / "pexpert/DEVELOPMENT/pe_bootargs.o.json",
            zba_stage / "pexpert/arm/pe_bootargs.c",
            relink / "pe_bootargs.o",
            zba_inc,
        )
        arm_init_obj = compile_xnu_json(
            xobj / "osfmk/DEVELOPMENT/arm_init.o.json",
            zba_stage / "osfmk/arm/arm_init.c",
            relink / "arm_init.o",
            [],
        )
        kern_sysctl_obj = compile_xnu_json(
            xobj / "bsd/DEVELOPMENT/kern_sysctl.o.json",
            zba_stage / "bsd/kern/kern_sysctl.c",
            relink / "kern_sysctl.o",
            [],
        )

        # Ensure early-boot codec objects depend on zero libc/heap symbols
        allowed_undef = {"_PE_state"}
        for obj_p, extra_allow in ((codec_obj, set()), (pe_ba_obj, {"_nt01_bootargs_expand"})):
            undef = subprocess.check_output(["xcrun", "nm", "-u", str(obj_p)], text=True).splitlines()
            bad_undef = [
                sym for sym in undef
                if sym and sym not in allowed_undef and sym not in extra_allow
                and not sym.startswith(("___ubsan_", "___stack_chk_"))
            ]
            if bad_undef:
                raise SystemExit(f"{obj_p.name} has unexpected undefined symbols: {bad_undef}")

        xnu_perf_objs["arm_init.o"] = arm_init_obj
        xnu_perf_objs["pe_bootargs.o"] = pe_ba_obj
        xnu_perf_objs["kern_sysctl.o"] = kern_sysctl_obj
        xnu_zba_codec_obj = codec_obj
    else:
        xnu_zba_codec_obj = None

    if args.ipsw_build == "24B156":
        sr_hdr_root = relink / "hdr-24B156"
        sr_hdr_dst = sr_hdr_root / "mach/shared_region.h"
        sr_hdr_dst.parent.mkdir(parents=True, exist_ok=True)
        sr_txt = (xnu_src / "osfmk/mach/shared_region.h").read_text()
        sr_old = "#define SHARED_REGION_SIZE_ARM64                0x180000000ULL"
        sr_new = "#define SHARED_REGION_SIZE_ARM64                0x200000000ULL"
        if sr_txt.count(sr_old) != 1:
            raise SystemExit(f"Expected 1 SHARED_REGION_SIZE_ARM64 in shared_region.h, found {sr_txt.count(sr_old)}")
        sr_hdr_dst.write_text(sr_txt.replace(sr_old, sr_new, 1))
    else:
        sr_hdr_root = None

    # 6e. Stage and compile QcomMemorySetup ExtMem KPI + drivers/QcomMemorySetup
    extmem_stager = ksrc / "scripts/stage-qcom-extmem-xnu.py"
    qms_src = ksrc / "drivers/QcomMemorySetup/QcomMemorySetup.cpp"
    xnu_qms_obj = None
    if extmem_stager.exists() and qms_src.exists():
        extmem_stage = relink / "xnu-extmem"
        subprocess.run(["python3", str(extmem_stager), str(xnu_src), str(extmem_stage)], check=True)
        extmem_inc = ([f"-I{sr_hdr_root}"] if sr_hdr_root is not None else []) + [f"-I{extmem_stage / 'osfmk'}"]
        for rel, jrel in (
            ("osfmk/arm/pmap/pmap_data.c", "osfmk/DEVELOPMENT/pmap_data.o.json"),
            ("osfmk/arm/pmap/pmap.c", "osfmk/DEVELOPMENT/pmap.o.json"),
            ("osfmk/arm64/arm_vm_init.c", "osfmk/DEVELOPMENT/arm_vm_init.o.json"),
            ("osfmk/arm64/machine_routines.c", "osfmk/DEVELOPMENT/machine_routines.o.json"),
            ("osfmk/arm64/sleh.c", "osfmk/DEVELOPMENT/sleh.o.json"),
            ("osfmk/vm/vm_resident.c", "osfmk/DEVELOPMENT/vm_resident.o.json"),
        ):
            out_o = relink / (Path(rel).stem + ".o")
            compile_xnu_json(xobj / jrel, extmem_stage / rel, out_o, extmem_inc)
            xnu_perf_objs[out_o.name] = out_o
        if sr_hdr_root is not None:
            sr_out_dir = relink / "sr-24B156"
            sr_out_dir.mkdir(parents=True, exist_ok=True)
            for rel, jrel in (
                ("osfmk/vm/vm_shared_region.c", "osfmk/DEVELOPMENT/vm_shared_region.o.json"),
                ("bsd/kern/kern_sig.c", "bsd/DEVELOPMENT/kern_sig.o.json"),
                ("bsd/vm/vm_unix.c", "bsd/DEVELOPMENT/vm_unix.o.json"),
            ):
                out_o = sr_out_dir / (Path(rel).stem + ".o")
                if out_o.name in xnu_perf_objs:
                    raise SystemExit(f"Collision in xnu_perf_objs for {out_o.name}")
                compile_xnu_json(xobj / jrel, xnu_src / rel, out_o, [f"-I{sr_hdr_root}"])
                xnu_perf_objs[out_o.name] = out_o
                print(f"recompiled {out_o.name} with 8 GiB SHARED_REGION_SIZE_ARM64")
        xnu_qms_obj = relocate_cstrings(
            compile_one(
                cxx_ufs,
                qms_src,
                relink / "QcomMemorySetup.o",
                [f"-I{ksrc / 'drivers/QcomMemorySetup'}", "-Wno-error"],
            ),
            "__qms_str",
        )

    # 6f. Stage and compile XNU sched_clutch.c with P -> E excess-load steal (nt01-e-steal-p)
    sched_src = xnu_src / "osfmk/kern/sched_clutch.c"
    sched_json = xobj / "osfmk/DEVELOPMENT/sched_clutch.o.json"
    if sched_src.exists() and sched_json.exists():
        sched_c = relink / "xnu-sched/osfmk/kern/sched_clutch.c"
        sched_c.parent.mkdir(parents=True, exist_ok=True)
        sched_txt = sched_src.read_text()
        sched_target = (
            "\t/* No foreign-enqueued threads found; find a thread to steal from all psets based on weights/loads etc. */\n"
            "\tthread = sched_edge_steal_thread(pset, pset->native_psets[0] | pset->foreign_psets[0]);\n"
            "\tif (thread == THREAD_NULL) {"
        )
        sched_repl = (
            "\t/* No foreign-enqueued threads found; find a thread to steal from all psets based on weights/loads etc. */\n"
            "\tthread = sched_edge_steal_thread(pset, pset->native_psets[0] | pset->foreign_psets[0]);\n"
            "\tif (thread == THREAD_NULL && pset->pset_type == PSET_AMP_E) {\n"
            "\t\tstatic int nt01_e_steal_p = -1;\n"
            "\t\tif (nt01_e_steal_p < 0) {\n"
            "\t\t\tuint32_t v = 1;\n"
            "\t\t\tPE_parse_boot_argn(\"nt01-e-steal-p\", &v, sizeof(v));\n"
            "\t\t\tnt01_e_steal_p = (int)v;\n"
            "\t\t}\n"
            "\t\tif (nt01_e_steal_p > 0) {\n"
            "\t\t\tconst int min_bucket = (nt01_e_steal_p >= 2) ? TH_BUCKET_SHARE_IN : TH_BUCKET_SHARE_DF;\n"
            "\t\t\tfor (pset_id_t other_id = 0; other_id < sched_num_psets && thread == THREAD_NULL; other_id++) {\n"
            "\t\t\t\tprocessor_set_t other = os_atomic_load(&pset_array[other_id], acquire);\n"
            "\t\t\t\tif ((other == PROCESSOR_SET_NULL) || (other->pset_type != PSET_AMP_P)) {\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tint other_cpus = pset_available_cpu_count(other);\n"
            "\t\t\t\tif ((other_cpus <= 0) ||\n"
            "\t\t\t\t    (os_atomic_load(&other->pset_runnable_depth[TH_BUCKET_SHARE_BG], relaxed) <= (uint32_t)other_cpus)) {\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tpset_lock(other);\n"
            "\t\t\t\tother_cpus = pset_available_cpu_count(other);\n"
            "\t\t\t\tif ((other_cpus > 0) &&\n"
            "\t\t\t\t    (os_atomic_load(&other->pset_runnable_depth[TH_BUCKET_SHARE_BG], relaxed) > (uint32_t)other_cpus)) {\n"
            "\t\t\t\t\tbitmap_t silos = os_atomic_load(other->pset_clutch_root.scr_populated_steal_silos, relaxed);\n"
            "\t\t\t\t\tint best_bucket = -1;\n"
            "\t\t\t\t\tint best_silo = -1;\n"
            "\t\t\t\t\tfor (int silo_id = lsb_first(silos); silo_id >= 0; silo_id = lsb_next(silos, silo_id)) {\n"
            "\t\t\t\t\t\tsched_edge_steal_silo_t steal_silo =\n"
            "\t\t\t\t\t\t    sched_edge_steal_silo_from_pset_id((pset_id_t)silo_id, &other->pset_clutch_root);\n"
            "\t\t\t\t\t\tbitmap_t populated_queues = os_atomic_load(steal_silo->sess_populated_steal_queues, relaxed);\n"
            "\t\t\t\t\t\tfor (int bucket = lsb_first(populated_queues);\n"
            "\t\t\t\t\t\t    (bucket >= 0) && (bucket < TH_BUCKET_SCHED_MAX);\n"
            "\t\t\t\t\t\t    bucket = lsb_next(populated_queues, bucket)) {\n"
            "\t\t\t\t\t\t\tif (bucket >= min_bucket && bucket > best_bucket) {\n"
            "\t\t\t\t\t\t\t\tbest_bucket = bucket;\n"
            "\t\t\t\t\t\t\t\tbest_silo = silo_id;\n"
            "\t\t\t\t\t\t\t}\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tif (best_bucket >= 0 && best_silo >= 0) {\n"
            "\t\t\t\t\t\tsched_edge_steal_silo_t steal_silo =\n"
            "\t\t\t\t\t\t    sched_edge_steal_silo_from_pset_id((pset_id_t)best_silo, &other->pset_clutch_root);\n"
            "\t\t\t\t\t\tstruct priority_queue_sched_max *steal_queue = &steal_silo->sess_steal_queues[best_bucket];\n"
            "\t\t\t\t\t\tsched_clutch_bucket_t clutch_bucket =\n"
            "\t\t\t\t\t\t    priority_queue_max(steal_queue, struct sched_clutch_bucket, scb_stealqlink);\n"
            "\t\t\t\t\t\tif (clutch_bucket != NULL) {\n"
            "\t\t\t\t\t\t\tthread_t cand = priority_queue_max(&clutch_bucket->scb_thread_runq,\n"
            "\t\t\t\t\t\t\t    struct thread, th_clutch_runq_link);\n"
            "\t\t\t\t\t\t\tif (cand != THREAD_NULL) {\n"
            "\t\t\t\t\t\t\t\tuint64_t now = mach_absolute_time();\n"
            "\t\t\t\t\t\t\t\tsched_clutch_thread_remove(&other->pset_clutch_root, cand, now,\n"
            "\t\t\t\t\t\t\t\t    SCHED_CLUTCH_BUCKET_OPTIONS_NONE);\n"
            "\t\t\t\t\t\t\t\tSCHED(update_pset_load_average)(other, now);\n"
            "\t\t\t\t\t\t\t\tKDBG(MACHDBG_CODE(DBG_MACH_SCHED_CLUTCH, MACH_SCHED_EDGE_STEAL) | DBG_FUNC_NONE,\n"
            "\t\t\t\t\t\t\t\t    thread_tid(cand), pset->pset_id, other->pset_id, 0);\n"
            "\t\t\t\t\t\t\t\tos_atomic_inc(&sheng_edge_cross_type_steals[0], relaxed);\n"
            "\t\t\t\t\t\t\t\tthread = cand;\n"
            "\t\t\t\t\t\t\t}\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t\tpset_unlock(other);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "\tif (thread == THREAD_NULL) {"
        )
        if sched_txt.count(sched_target) != 1:
            raise SystemExit(f"Unexpected sched_clutch.c target count: {sched_txt.count(sched_target)}")
        sched_txt = sched_txt.replace(sched_target, sched_repl, 1)
        edge_target = (
            "\t\t\t\tif ((src_pset->pset_type == PSET_AMP_E) && (dst_pset->pset_type == PSET_AMP_P) &&\n"
            "\t\t\t\t    (bucket == PERMISSIVE_MIGRATION_BUCKET)) {\n"
            "\t\t\t\t\t/* sheng: the steal gate of the E -> P edge, see above */\n"
            "\t\t\t\t\tedge_config.sce_migration_allowed = 1;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tsched_edge_config_set(src_pset_id, dst_pset_id, bucket, edge_config);"
        )
        edge_repl = (
            "\t\t\t\tif ((src_pset->pset_type == PSET_AMP_E) && (dst_pset->pset_type == PSET_AMP_P)) {\n"
            "\t\t\t\t\tif (bucket == PERMISSIVE_MIGRATION_BUCKET) {\n"
            "\t\t\t\t\t\t/* sheng: the steal gate of the E -> P edge, see above */\n"
            "\t\t\t\t\t\tedge_config.sce_migration_allowed = 1;\n"
            "\t\t\t\t\t} else if (bucket >= TH_BUCKET_SHARE_UT) {\n"
            "\t\t\t\t\t\tstatic int nt01_p_no_steal_bg = -1;\n"
            "\t\t\t\t\t\tif (nt01_p_no_steal_bg < 0) {\n"
            "\t\t\t\t\t\t\tuint32_t v = 1;\n"
            "\t\t\t\t\t\t\tPE_parse_boot_argn(\"nt01-p-no-steal-bg\", &v, sizeof(v));\n"
            "\t\t\t\t\t\t\tnt01_p_no_steal_bg = (int)v;\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t\tif (nt01_p_no_steal_bg >= 1) {\n"
            "\t\t\t\t\t\t\tedge_config.sce_steal_allowed = 0;\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t\tsched_edge_config_set(src_pset_id, dst_pset_id, bucket, edge_config);"
        )
        if sched_txt.count(edge_target) != 1:
            raise SystemExit(f"Unexpected sched_clutch.c edge target count: {sched_txt.count(edge_target)}")
        sched_c.write_text(sched_txt.replace(edge_target, edge_repl, 1))
        xnu_perf_objs["sched_clutch.o"] = compile_xnu_json(
            sched_json,
            sched_c,
            relink / "sched_clutch.o",
            [],
        )

    # 6g. Stage and compile XNU osfmk/arm/cpu_common.c with NT01 IPI signal attribution
    cpu_common_src = xnu_src / "osfmk/arm/cpu_common.c"
    cpu_common_json = xobj / "osfmk/DEVELOPMENT/cpu_common.o.json"
    if cpu_common_src.exists() and cpu_common_json.exists():
        cpu_common_c = relink / "xnu-ipi/osfmk/arm/cpu_common.c"
        cpu_common_c.parent.mkdir(parents=True, exist_ok=True)
        cc_txt = cpu_common_src.read_text()
        cc_decl_target = "static kern_return_t\ncpu_signal_internal("
        cc_decl_repl = (
            "/* NT01 IPI signal attribution (heap-backed): 0:tot 1:nop 2:ast 3:xcall 4:xcallImm 5:tloc 6:def 7:mnt 8:oth 9:defer_true 10:self */\n"
            "struct nt01_ipi_stats {\n"
            "\tuint64_t sig_cnt[16];\n"
            "\tuint64_t mat[8][8];\n"
            "};\n"
            "struct nt01_ipi_stats *nt01_ipi_stats_ptr;\n\n"
            + cc_decl_target
        )
        if cc_txt.count(cc_decl_target) != 1:
            raise SystemExit(f"Unexpected cpu_common.c decl target count: {cc_txt.count(cc_decl_target)}")
        cc_txt = cc_txt.replace(cc_decl_target, cc_decl_repl, 1)

        cc_hook_target = "\tif (!(target_proc->cpu_signal & SIGPdisabled)) {"
        cc_hook_repl = cc_hook_target + (
            "\n"
            "\t\tstruct nt01_ipi_stats *st = os_atomic_load(&nt01_ipi_stats_ptr, acquire);\n"
            "\t\tif (st != NULL) {\n"
            "\t\t\tos_atomic_inc(&st->sig_cnt[0], relaxed);\n"
            "\t\t\tos_atomic_inc(&st->mat[current_proc->cpu_number & 7][target_proc->cpu_number & 7], relaxed);\n"
            "\t\t\tif (defer) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[9], relaxed);\n"
            "\t\t\t}\n"
            "\t\t\tif (current_proc == target_proc) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[10], relaxed);\n"
            "\t\t\t}\n"
            "\t\t\tif (signal == SIGPnop) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[1], relaxed);\n"
            "\t\t\t} else if (signal == SIGPast) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[2], relaxed);\n"
            "\t\t\t} else if (signal == SIGPxcall) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[3], relaxed);\n"
            "\t\t\t} else if (signal == SIGPxcallImm) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[4], relaxed);\n"
            "\t\t\t} else if (signal == SIGPTimerLocal) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[5], relaxed);\n"
            "\t\t\t} else if (signal == SIGPdeferred) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[6], relaxed);\n"
            "\t\t\t} else if (signal == SIGPMaintenance) {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[7], relaxed);\n"
            "\t\t\t} else {\n"
            "\t\t\t\tos_atomic_inc(&st->sig_cnt[8], relaxed);\n"
            "\t\t\t}\n"
            "\t\t}"
        )
        if cc_txt.count(cc_hook_target) != 1:
            raise SystemExit(f"Unexpected cpu_common.c hook target count: {cc_txt.count(cc_hook_target)}")
        cpu_common_c.write_text(cc_txt.replace(cc_hook_target, cc_hook_repl, 1))
        xnu_perf_objs["cpu_common.o"] = compile_xnu_json(
            cpu_common_json,
            cpu_common_c,
            relink / "cpu_common.o",
            [],
        )

    # 6h. Stage and compile XNU osfmk/kern/sched_prim.c with sched_ipi_action event + TID + stack attribution (heap-backed)
    sp_src = xnu_src / "osfmk/kern/sched_prim.c"
    sp_json = xobj / "osfmk/DEVELOPMENT/sched_prim.o.json"
    if sp_src.exists() and sp_json.exists():
        sp_c = relink / "xnu-sipi/osfmk/kern/sched_prim.c"
        sp_c.parent.mkdir(parents=True, exist_ok=True)
        sp_txt = sp_src.read_text()
        sp_decl_target = "sched_ipi_type_t\nsched_ipi_action(processor_t dst, thread_t thread, sched_ipi_event_t event)"
        sp_decl_repl = (
            "struct nt01_sipi_stats {\n"
            "\tuint64_t ref_addr;\n"
            "\tuint64_t ev[16];\n"
            "\tuint64_t tid[64];\n"
            "\tuint64_t cnt[64];\n"
            "\tuint64_t cont[64];\n"
            "\tuint64_t param[64];\n"
            "\tuint64_t pri[64];\n"
            "\tuint64_t w_ra[64][6];\n"
            "\tuint64_t src_tid[64];\n"
            "\tuint64_t src_cnt[64];\n"
            "\tuint64_t src_pri[64];\n"
            "\tuint64_t s_ra[64][6];\n"
            "\tchar w_name[64][16];\n"
            "\tchar s_name[64][16];\n"
            "};\n"
            "struct nt01_sipi_stats *nt01_sipi_stats_ptr;\n\n"
            + sp_decl_target
        )
        if sp_txt.count(sp_decl_target) != 1:
            raise SystemExit(f"Unexpected sched_prim.c decl target count: {sp_txt.count(sp_decl_target)}")
        sp_txt = sp_txt.replace(sp_decl_target, sp_decl_repl, 1)

        sp_hook_target = (
            "\tdefault:\n"
            "\t\tprocessor_set_pending_AST_URGENT(pset, dst, thread, SCHED_AST_URGENT_SET_REASON_IPI_DEFAULT);\n"
            "\t\tatomic_bit_set(&pset->pending_AST_PREEMPT_cpu_mask, dst->cpu_id, memory_order_relaxed);\n"
            "\t\tbreak;\n"
            "\t}\n"
            "\treturn ipi_type;\n"
            "}"
        )
        sp_hook_repl = (
            "\tdefault:\n"
            "\t\tprocessor_set_pending_AST_URGENT(pset, dst, thread, SCHED_AST_URGENT_SET_REASON_IPI_DEFAULT);\n"
            "\t\tatomic_bit_set(&pset->pending_AST_PREEMPT_cpu_mask, dst->cpu_id, memory_order_relaxed);\n"
            "\t\tbreak;\n"
            "\t}\n"
            "\t{\n"
            "\t\tstruct nt01_sipi_stats *sp = os_atomic_load(&nt01_sipi_stats_ptr, acquire);\n"
            "\t\tif (sp != NULL) {\n"
            "\t\t\tif (os_atomic_load(&sp->ref_addr, relaxed) == 0) {\n"
            "\t\t\t\tos_atomic_store(&sp->ref_addr, (uint64_t)(uintptr_t)&sched_ipi_action, relaxed);\n"
            "\t\t\t}\n"
            "\t\t\tunsigned ev_slot = 15;\n"
            "\t\t\tif (event == SCHED_IPI_EVENT_SPILL) {\n"
            "\t\t\t\tev_slot = dst_idle ? 0 : 1;\n"
            "\t\t\t} else if (event == SCHED_IPI_EVENT_SMT_REBAL) {\n"
            "\t\t\t\tev_slot = dst_idle ? 2 : 3;\n"
            "\t\t\t} else if (event == SCHED_IPI_EVENT_REBALANCE) {\n"
            "\t\t\t\tev_slot = dst_idle ? 4 : 5;\n"
            "\t\t\t} else if (event == SCHED_IPI_EVENT_BOUND_THR) {\n"
            "\t\t\t\tev_slot = dst_idle ? 6 : 7;\n"
            "\t\t\t} else if (event == SCHED_IPI_EVENT_RT_PREEMPT) {\n"
            "\t\t\t\tev_slot = dst_idle ? 8 : 9;\n"
            "\t\t\t} else if (event == SCHED_IPI_EVENT_PREEMPT) {\n"
            "\t\t\t\tif (thread && (thread->sched_pri >= BASEPRI_RTQUEUES)) {\n"
            "\t\t\t\t\tev_slot = dst_idle ? 10 : 11;\n"
            "\t\t\t\t} else {\n"
            "\t\t\t\t\tev_slot = dst_idle ? 12 : 13;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tos_atomic_inc(&sp->ev[ev_slot], relaxed);\n"
            "\t\t\tuint64_t wkey = thread ? thread_tid(thread) : ((uint64_t)(dst->cpu_id & 7) | (1ULL << 63));\n"
            "\t\t\tunsigned wbase = (unsigned)((wkey * 2654435761ULL) >> 26) & 63u;\n"
            "\t\t\tint w_snap_idx = -1;\n"
            "\t\t\tfor (unsigned p = 0; p < 16u; p++) {\n"
            "\t\t\t\tunsigned si = (wbase + p) & 63u;\n"
            "\t\t\t\tuint64_t cur = os_atomic_load(&sp->tid[si], relaxed);\n"
            "\t\t\t\tif (cur == wkey) {\n"
            "\t\t\t\t\tuint64_t wn = os_atomic_add(&sp->cnt[si], 1ULL, relaxed);\n"
            "\t\t\t\t\tif ((wn & 0xffULL) == 1ULL) { w_snap_idx = (int)si; }\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif (cur == 0 && os_atomic_cmpxchg(&sp->tid[si], (uint64_t)0, wkey, relaxed)) {\n"
            "\t\t\t\t\tuint64_t wn = os_atomic_add(&sp->cnt[si], 1ULL, relaxed);\n"
            "\t\t\t\t\tif ((wn & 0xffULL) == 1ULL) { w_snap_idx = (int)si; }\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tthread_t cur_th = current_thread();\n"
            "\t\t\tuint64_t skey = cur_th ? thread_tid(cur_th) : 0;\n"
            "\t\t\tint s_snap_idx = -1;\n"
            "\t\t\tif (skey != 0) {\n"
            "\t\t\t\tunsigned sbase = (unsigned)((skey * 2654435761ULL) >> 26) & 63u;\n"
            "\t\t\t\tfor (unsigned p = 0; p < 16u; p++) {\n"
            "\t\t\t\t\tunsigned si = (sbase + p) & 63u;\n"
            "\t\t\t\t\tuint64_t cur = os_atomic_load(&sp->src_tid[si], relaxed);\n"
            "\t\t\t\t\tif (cur == skey) {\n"
            "\t\t\t\t\t\tuint64_t sn = os_atomic_add(&sp->src_cnt[si], 1ULL, relaxed);\n"
            "\t\t\t\t\t\tif ((sn & 0xffULL) == 1ULL) { s_snap_idx = (int)si; }\n"
            "\t\t\t\t\t\tbreak;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tif (cur == 0 && os_atomic_cmpxchg(&sp->src_tid[si], (uint64_t)0, skey, relaxed)) {\n"
            "\t\t\t\t\t\tuint64_t sn = os_atomic_add(&sp->src_cnt[si], 1ULL, relaxed);\n"
            "\t\t\t\t\t\tif ((sn & 0xffULL) == 1ULL) { s_snap_idx = (int)si; }\n"
            "\t\t\t\t\t\tbreak;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t\tif (w_snap_idx >= 0 || s_snap_idx >= 0) {\n"
            "\t\t\t\tuintptr_t sp_base = (uintptr_t)&ipi_type;\n"
            "\t\t\t\tuintptr_t fp = (uintptr_t)__builtin_frame_address(0);\n"
            "\t\t\t\tuint64_t ras[6] = {0, 0, 0, 0, 0, 0};\n"
            "\t\t\t\tfor (int fi = 0; fi < 6; fi++) {\n"
            "\t\t\t\t\tif (fp < sp_base || fp >= sp_base + 0x3800ULL || (fp & 7ULL) != 0) {\n"
            "\t\t\t\t\t\tbreak;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tconst uintptr_t *fp_p = (const uintptr_t *)fp;\n"
            "\t\t\t\t\tuintptr_t next_fp = fp_p[0];\n"
            "\t\t\t\t\tras[fi] = (uint64_t)fp_p[1];\n"
            "\t\t\t\t\tif (next_fp <= fp) {\n"
            "\t\t\t\t\t\tbreak;\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tfp = next_fp;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif (w_snap_idx >= 0) {\n"
            "\t\t\t\t\tos_atomic_store(&sp->cont[w_snap_idx], thread ? (uint64_t)(uintptr_t)thread->continuation : 0ULL, relaxed);\n"
            "\t\t\t\t\tos_atomic_store(&sp->param[w_snap_idx], thread ? (uint64_t)(uintptr_t)thread->parameter : 0ULL, relaxed);\n"
            "\t\t\t\t\tos_atomic_store(&sp->pri[w_snap_idx], thread ? (uint64_t)thread->sched_pri : 0ULL, relaxed);\n"
            "\t\t\t\t\tfor (int fi = 0; fi < 6; fi++) {\n"
            "\t\t\t\t\t\tos_atomic_store(&sp->w_ra[w_snap_idx][fi], ras[fi], relaxed);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tconst char *wnm = \"kern\";\n"
            "\t\t\t\t\tif (thread != NULL) {\n"
            "\t\t\t\t\t\ttask_t wt = get_threadtask(thread);\n"
            "\t\t\t\t\t\tvoid *wb = wt ? get_bsdtask_info(wt) : NULL;\n"
            "\t\t\t\t\t\tif (wb != NULL) {\n"
            "\t\t\t\t\t\t\tconst char *pn = proc_name_address(wb);\n"
            "\t\t\t\t\t\t\tif (pn && pn[0]) { wnm = pn; }\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tfor (int ci = 0; ci < 15; ci++) {\n"
            "\t\t\t\t\t\tsp->w_name[w_snap_idx][ci] = wnm[ci];\n"
            "\t\t\t\t\t\tif (wnm[ci] == '\\0') { break; }\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tsp->w_name[w_snap_idx][15] = '\\0';\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif (s_snap_idx >= 0) {\n"
            "\t\t\t\t\tos_atomic_store(&sp->src_pri[s_snap_idx], cur_th ? (uint64_t)cur_th->sched_pri : 0ULL, relaxed);\n"
            "\t\t\t\t\tfor (int fi = 0; fi < 6; fi++) {\n"
            "\t\t\t\t\t\tos_atomic_store(&sp->s_ra[s_snap_idx][fi], ras[fi], relaxed);\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tconst char *snm = \"kern\";\n"
            "\t\t\t\t\tif (cur_th != NULL) {\n"
            "\t\t\t\t\t\ttask_t st = get_threadtask(cur_th);\n"
            "\t\t\t\t\t\tvoid *sb = st ? get_bsdtask_info(st) : NULL;\n"
            "\t\t\t\t\t\tif (sb != NULL) {\n"
            "\t\t\t\t\t\t\tconst char *pn = proc_name_address(sb);\n"
            "\t\t\t\t\t\t\tif (pn && pn[0]) { snm = pn; }\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tfor (int ci = 0; ci < 15; ci++) {\n"
            "\t\t\t\t\t\tsp->s_name[s_snap_idx][ci] = snm[ci];\n"
            "\t\t\t\t\t\tif (snm[ci] == '\\0') { break; }\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\tsp->s_name[s_snap_idx][15] = '\\0';\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "\treturn ipi_type;\n"
            "}"
        )
        if sp_txt.count(sp_hook_target) != 1:
            raise SystemExit(f"Unexpected sched_prim.c hook target count: {sp_txt.count(sp_hook_target)}")
        sp_txt = sp_txt.replace(sp_hook_target, sp_hook_repl, 1)

        sp_launch_iso_patches = [
            (
                "tier_globals",
                "static struct nt01_pcore_tier_info nt01_pcore_tiers;\nstatic uint64_t nt01_pcore_tiers_printed_mask;\n",
                (
                    "extern void proc_starttime_kdp(void *p, uint64_t *tv_sec, uint64_t *tv_usec, uint64_t *abstime);\n"
                    "static struct nt01_pcore_tier_info nt01_pcore_tiers;\n"
                    "static uint64_t nt01_pcore_tiers_printed_mask;\n"
                    "static uint64_t nt01_launch_iso_abs;\n"
                    "static uint32_t nt01_launch_iso_ms = 0u;\n"
                    "static uint32_t nt01_sb_prime = 1u;\n"
                    "uint64_t nt01_launch_iso_demotes;\n"
                    "uint64_t nt01_sb_preempts;\n"
                ),
            ),
            (
                "thread_tier",
                (
                    "static inline enum nt01_sched_tier\n"
                    "nt01_thread_tier(thread_t thread)\n"
                    "{\n"
                    "\tint pri = thread->sched_pri;\n"
                    "\tif (pri >= BASEPRI_RTQUEUES) {\n"
                    "\t\treturn NT01_TIER_KERNEL;\n"
                    "\t}\n"
                    "\tif (pri >= 80) {\n"
                    "\t\treturn NT01_TIER_KERNEL;\n"
                    "\t}\n"
                    "\ttask_t task = get_threadtask_early(thread);\n"
                    "\tint role = (task != TASK_NULL) ? proc_get_effective_task_policy(task, TASK_POLICY_ROLE) : TASK_UNSPECIFIED;\n"
                    "\tif ((role == TASK_GRAPHICS_SERVER && pri >= 47) || (pri >= 60 && pri < 80)) {\n"
                    "\t\treturn NT01_TIER_COMP;\n"
                    "\t}\n"
                    "\tif (pri >= 47 && pri < 60) {\n"
                    "\t\tif (role == TASK_FOREGROUND_APPLICATION &&\n"
                    "\t\t    (thread_get_tag(thread) & THREAD_TAG_MAINTHREAD) != 0 &&\n"
                    "\t\t    !nt01_is_secondary_fg_proc(task)) {\n"
                    "\t\t\treturn NT01_TIER_FG_UI;\n"
                    "\t\t}\n"
                    "\t\treturn NT01_TIER_OTHER_HIGH;\n"
                    "\t}\n"
                    "\treturn NT01_TIER_WORKER;\n"
                    "}\n"
                ),
                (
                    "static inline bool\n"
                    "nt01_is_springboard_task(task_t task)\n"
                    "{\n"
                    "\tif (task == TASK_NULL) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tvoid *bsd = get_bsdtask_info(task);\n"
                    "\tif (bsd == NULL) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tconst char *nm = proc_name_address(bsd);\n"
                    "\treturn (nm != NULL && nm[0] == 'S' && nm[1] == 'p' && nt01_str_starts_with(nm, \"SpringBoard\"));\n"
                    "}\n\n"
                    "static inline bool\n"
                    "nt01_is_cold_launch_fg_proc(task_t task)\n"
                    "{\n"
                    "\tuint64_t iso_abs = nt01_launch_iso_abs;\n"
                    "\tif (iso_abs == 0ULL || task == TASK_NULL) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tvoid *bsd = get_bsdtask_info(task);\n"
                    "\tif (bsd == NULL) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tconst char *nm = proc_name_address(bsd);\n"
                    "\tif (nm != NULL && nm[0] == 'S' && nm[1] == 'p' && nt01_str_starts_with(nm, \"SpringBoard\")) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tuint64_t start_abs = 0ULL;\n"
                    "\tproc_starttime_kdp(bsd, NULL, NULL, &start_abs);\n"
                    "\tif (start_abs == 0ULL) {\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tuint64_t now = mach_absolute_time();\n"
                    "\tif (now >= start_abs && (now - start_abs) < iso_abs) {\n"
                    "\t\tos_atomic_inc(&nt01_launch_iso_demotes, relaxed);\n"
                    "\t\treturn true;\n"
                    "\t}\n"
                    "\treturn false;\n"
                    "}\n\n"
                    "static inline enum nt01_sched_tier\n"
                    "nt01_thread_tier(thread_t thread)\n"
                    "{\n"
                    "\tint pri = thread->sched_pri;\n"
                    "\tif (pri >= BASEPRI_RTQUEUES) {\n"
                    "\t\treturn NT01_TIER_KERNEL;\n"
                    "\t}\n"
                    "\tif (pri >= 80) {\n"
                    "\t\treturn NT01_TIER_KERNEL;\n"
                    "\t}\n"
                    "\ttask_t task = get_threadtask_early(thread);\n"
                    "\tint role = (task != TASK_NULL) ? proc_get_effective_task_policy(task, TASK_POLICY_ROLE) : TASK_UNSPECIFIED;\n"
                    "\tif ((role == TASK_GRAPHICS_SERVER && pri >= 47) || (pri >= 60 && pri < 80)) {\n"
                    "\t\treturn NT01_TIER_COMP;\n"
                    "\t}\n"
                    "\tif (pri >= 47 && pri < 60) {\n"
                    "\t\tif (role == TASK_FOREGROUND_APPLICATION &&\n"
                    "\t\t    (thread_get_tag(thread) & THREAD_TAG_MAINTHREAD) != 0 &&\n"
                    "\t\t    !nt01_is_secondary_fg_proc(task) &&\n"
                    "\t\t    !nt01_is_cold_launch_fg_proc(task)) {\n"
                    "\t\t\treturn NT01_TIER_FG_UI;\n"
                    "\t\t}\n"
                    "\t\treturn NT01_TIER_OTHER_HIGH;\n"
                    "\t}\n"
                    "\tif (pri >= 31 && pri < 47 && nt01_is_springboard_task(task)) {\n"
                    "\t\treturn NT01_TIER_OTHER_HIGH;\n"
                    "\t}\n"
                    "\treturn NT01_TIER_WORKER;\n"
                    "}\n\n"
                    "static inline int\n"
                    "nt01_ui_rank(thread_t thread)\n"
                    "{\n"
                    "\tif (thread == THREAD_NULL || nt01_thread_tier(thread) != NT01_TIER_FG_UI) {\n"
                    "\t\treturn 0;\n"
                    "\t}\n"
                    "\tif (nt01_sb_prime != 0u && nt01_is_springboard_task(get_threadtask_early(thread))) {\n"
                    "\t\treturn 2;\n"
                    "\t}\n"
                    "\treturn 1;\n"
                    "}\n"
                ),
            ),
            (
                "boot_args_log",
                (
                    "\tnt01_pcore_tiers = info;\n"
                    "\tif (__builtin_popcountll(online) >= 4 && nt01_pcore_tiers_printed_mask != online) {\n"
                    "\t\tnt01_pcore_tiers_printed_mask = online;\n"
                    "\t\tprintf(\"NT01_PCORE_TIERS online=0x%llx prime=0x%llx big=0x%llx mid=0x%llx ui=0x%llx comp=0x%llx other=0x%llx\\n\",\n"
                    "\t\t    (unsigned long long)info.online_mask,\n"
                    "\t\t    (unsigned long long)info.prime_mask,\n"
                    "\t\t    (unsigned long long)info.big_mask,\n"
                    "\t\t    (unsigned long long)info.mid_mask,\n"
                    "\t\t    (unsigned long long)info.ui_mask,\n"
                    "\t\t    (unsigned long long)info.comp_mask,\n"
                    "\t\t    (unsigned long long)info.other_big_mask);\n"
                ),
                (
                    "\t{\n"
                    "\t\tuint32_t iso_ms = 0u;\n"
                    "\t\t(void)PE_parse_boot_argn(\"nt01-launch-iso-ms\", &iso_ms, sizeof(iso_ms));\n"
                    "\t\tnt01_launch_iso_ms = iso_ms;\n"
                    "\t\tif (iso_ms > 0u) {\n"
                    "\t\t\tuint64_t abs_val = 0ULL;\n"
                    "\t\t\tnanoseconds_to_absolutetime((uint64_t)iso_ms * 1000000ULL, &abs_val);\n"
                    "\t\t\tnt01_launch_iso_abs = abs_val;\n"
                    "\t\t} else {\n"
                    "\t\t\tnt01_launch_iso_abs = 0ULL;\n"
                    "\t\t}\n"
                    "\t\tuint32_t sb_p = 1u;\n"
                    "\t\t(void)PE_parse_boot_argn(\"nt01-sb-prime\", &sb_p, sizeof(sb_p));\n"
                    "\t\tnt01_sb_prime = sb_p;\n"
                    "\t}\n"
                    "\tnt01_pcore_tiers = info;\n"
                    "\tif (__builtin_popcountll(online) >= 4 && nt01_pcore_tiers_printed_mask != online) {\n"
                    "\t\tnt01_pcore_tiers_printed_mask = online;\n"
                    "\t\tprintf(\"NT01_PCORE_TIERS online=0x%llx prime=0x%llx big=0x%llx mid=0x%llx ui=0x%llx comp=0x%llx other=0x%llx launch_iso_ms=%u sb_prime=%u\\n\",\n"
                    "\t\t    (unsigned long long)info.online_mask,\n"
                    "\t\t    (unsigned long long)info.prime_mask,\n"
                    "\t\t    (unsigned long long)info.big_mask,\n"
                    "\t\t    (unsigned long long)info.mid_mask,\n"
                    "\t\t    (unsigned long long)info.ui_mask,\n"
                    "\t\t    (unsigned long long)info.comp_mask,\n"
                    "\t\t    (unsigned long long)info.other_big_mask,\n"
                    "\t\t    (unsigned)nt01_launch_iso_ms,\n"
                    "\t\t    (unsigned)nt01_sb_prime);\n"
                ),
            ),
            (
                "find_preemptible",
                (
                    "static inline int\n"
                    "nt01_find_preemptible(uint64_t preempt_map, uint64_t mask, int pri, bool check_non_ui)\n"
                    "{\n"
                    "\tuint64_t cand = preempt_map & mask;\n"
                    "\tfor (int c = lsb_first(cand); c >= 0; c = lsb_next(cand, c)) {\n"
                    "\t\tprocessor_t p = processor_array[c];\n"
                    "\t\tif (p == PROCESSOR_NULL) {\n"
                    "\t\t\tcontinue;\n"
                    "\t\t}\n"
                    "\t\tif (p->current_pri < pri) {\n"
                    "\t\t\treturn c;\n"
                    "\t\t}\n"
                    "\t\tif (check_non_ui && p->current_pri < 60) {\n"
                    "\t\t\tthread_t cur = p->active_thread;\n"
                    "\t\t\tif (cur != THREAD_NULL && nt01_thread_tier(cur) != NT01_TIER_FG_UI) {\n"
                    "\t\t\t\treturn c;\n"
                    "\t\t\t}\n"
                    "\t\t}\n"
                    "\t}\n"
                    "\treturn -1;\n"
                    "}\n"
                ),
                (
                    "static inline int\n"
                    "nt01_find_preemptible(uint64_t preempt_map, uint64_t mask, int pri, int req_ui_rank)\n"
                    "{\n"
                    "\tuint64_t cand = preempt_map & mask;\n"
                    "\tfor (int c = lsb_first(cand); c >= 0; c = lsb_next(cand, c)) {\n"
                    "\t\tprocessor_t p = processor_array[c];\n"
                    "\t\tif (p == PROCESSOR_NULL) {\n"
                    "\t\t\tcontinue;\n"
                    "\t\t}\n"
                    "\t\tif (p->current_pri < pri) {\n"
                    "\t\t\treturn c;\n"
                    "\t\t}\n"
                    "\t\tif (req_ui_rank > 0 && p->current_pri < 60) {\n"
                    "\t\t\tthread_t cur = p->active_thread;\n"
                    "\t\t\tif (cur != THREAD_NULL) {\n"
                    "\t\t\t\tint cur_rank = nt01_ui_rank(cur);\n"
                    "\t\t\t\tif (cur_rank < req_ui_rank) {\n"
                    "\t\t\t\t\tif (req_ui_rank >= 2 && cur_rank == 1) {\n"
                    "\t\t\t\t\t\tos_atomic_inc(&nt01_sb_preempts, relaxed);\n"
                    "\t\t\t\t\t}\n"
                    "\t\t\t\t\treturn c;\n"
                    "\t\t\t\t}\n"
                    "\t\t\t}\n"
                    "\t\t}\n"
                    "\t}\n"
                    "\treturn -1;\n"
                    "}\n"
                ),
            ),
            (
                "pick_pcore_fg_other",
                (
                    "\tcase NT01_TIER_FG_UI: {\n"
                    "\t\tpicked = lsb_first(idle_map & t->ui_mask);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->ui_mask, pri, true);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tuint64_t ui_all_active = (pset->cpu_state_map[PROCESSOR_RUNNING] | pset->cpu_state_map[PROCESSOR_DISPATCHING]) &\n"
                    "\t\t    pset->recommended_bitmask & t->ui_mask;\n"
                    "\t\tpicked = nt01_find_preemptible(ui_all_active, t->ui_mask, pri, true);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = lsb_first(idle_map & t->other_big_mask);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->other_big_mask, pri, true);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\treturn nt01_pick_from_masks(idle_map, t->comp_mask, t->mid_mask, 0ULL, 0ULL);\n"
                    "\t}\n"
                    "\tcase NT01_TIER_OTHER_HIGH:\n"
                    "\t\treturn nt01_pick_from_masks(idle_map, t->other_big_mask, t->mid_mask, t->comp_mask, t->ui_mask);\n"
                ),
                (
                    "\tcase NT01_TIER_FG_UI: {\n"
                    "\t\tint ur = nt01_ui_rank(thread);\n"
                    "\t\tpicked = lsb_first(idle_map & t->ui_mask);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->ui_mask, pri, ur);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tuint64_t ui_all_active = (pset->cpu_state_map[PROCESSOR_RUNNING] | pset->cpu_state_map[PROCESSOR_DISPATCHING]) &\n"
                    "\t\t    pset->recommended_bitmask & t->ui_mask;\n"
                    "\t\tpicked = nt01_find_preemptible(ui_all_active, t->ui_mask, pri, ur);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = lsb_first(idle_map & t->other_big_mask);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->other_big_mask, pri, ur);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\treturn nt01_pick_from_masks(idle_map, t->comp_mask, t->mid_mask, 0ULL, 0ULL);\n"
                    "\t}\n"
                    "\tcase NT01_TIER_OTHER_HIGH: {\n"
                    "\t\tpicked = nt01_pick_from_masks(idle_map, t->other_big_mask, t->mid_mask, 0ULL, 0ULL);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->other_big_mask, pri, 0);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\tpicked = nt01_find_preemptible(preempt_map, t->mid_mask, pri, 0);\n"
                    "\t\tif (picked >= 0) return picked;\n"
                    "\t\treturn nt01_pick_from_masks(idle_map, t->comp_mask, t->ui_mask, 0ULL, 0ULL);\n"
                    "\t}\n"
                ),
            ),
            (
                "pcore_avoid",
                (
                    "\tif (tier == NT01_TIER_FG_UI) {\n"
                    "\t\tif (cid_bit & t->ui_mask) {\n"
                    "\t\t\treturn false;\n"
                    "\t\t}\n"
                    "\t\tuint64_t ui_all_active = (cur_pset->cpu_state_map[PROCESSOR_RUNNING] | cur_pset->cpu_state_map[PROCESSOR_DISPATCHING]) &\n"
                    "\t\t    cur_pset->recommended_bitmask & t->ui_mask;\n"
                    "\t\tif ((idle_map & t->ui_mask) != 0 ||\n"
                    "\t\t    nt01_find_preemptible(preempt_map, t->ui_mask, thread->sched_pri, true) >= 0 ||\n"
                    "\t\t    nt01_find_preemptible(ui_all_active, t->ui_mask, thread->sched_pri, true) >= 0) {\n"
                    "\t\t\treturn true;\n"
                    "\t\t}\n"
                    "\t\tif ((cid_bit & t->mid_mask) != 0 &&\n"
                    "\t\t    ((idle_map & t->other_big_mask) != 0 ||\n"
                    "\t\t     nt01_find_preemptible(preempt_map, t->other_big_mask, thread->sched_pri, true) >= 0)) {\n"
                    "\t\t\treturn true;\n"
                    "\t\t}\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tif ((cid_bit & (t->ui_mask | t->comp_mask)) != 0 &&\n"
                    "\t    (idle_map & (t->other_big_mask | t->mid_mask)) != 0) {\n"
                    "\t\treturn true;\n"
                    "\t}\n"
                ),
                (
                    "\tif (tier == NT01_TIER_FG_UI) {\n"
                    "\t\tif (cid_bit & t->ui_mask) {\n"
                    "\t\t\treturn false;\n"
                    "\t\t}\n"
                    "\t\tint ur = nt01_ui_rank(thread);\n"
                    "\t\tuint64_t ui_all_active = (cur_pset->cpu_state_map[PROCESSOR_RUNNING] | cur_pset->cpu_state_map[PROCESSOR_DISPATCHING]) &\n"
                    "\t\t    cur_pset->recommended_bitmask & t->ui_mask;\n"
                    "\t\tif ((idle_map & t->ui_mask) != 0 ||\n"
                    "\t\t    nt01_find_preemptible(preempt_map, t->ui_mask, thread->sched_pri, ur) >= 0 ||\n"
                    "\t\t    nt01_find_preemptible(ui_all_active, t->ui_mask, thread->sched_pri, ur) >= 0) {\n"
                    "\t\t\treturn true;\n"
                    "\t\t}\n"
                    "\t\tif ((cid_bit & t->mid_mask) != 0 &&\n"
                    "\t\t    ((idle_map & t->other_big_mask) != 0 ||\n"
                    "\t\t     nt01_find_preemptible(preempt_map, t->other_big_mask, thread->sched_pri, ur) >= 0)) {\n"
                    "\t\t\treturn true;\n"
                    "\t\t}\n"
                    "\t\treturn false;\n"
                    "\t}\n"
                    "\tif ((cid_bit & (t->ui_mask | t->comp_mask)) != 0 &&\n"
                    "\t    ((idle_map & (t->other_big_mask | t->mid_mask)) != 0 ||\n"
                    "\t     (tier == NT01_TIER_OTHER_HIGH &&\n"
                    "\t      (nt01_find_preemptible(preempt_map, t->other_big_mask, thread->sched_pri, 0) >= 0 ||\n"
                    "\t       nt01_find_preemptible(preempt_map, t->mid_mask, thread->sched_pri, 0) >= 0)))) {\n"
                    "\t\treturn true;\n"
                    "\t}\n"
                ),
            ),
            (
                "keep_ui",
                (
                    "\treturn (nt01_thread_tier(cur_thread) == NT01_TIER_FG_UI &&\n"
                    "\t    nt01_thread_tier(cand_thread) != NT01_TIER_FG_UI);\n"
                ),
                (
                    "\treturn (nt01_ui_rank(cur_thread) > nt01_ui_rank(cand_thread));\n"
                ),
            ),
            (
                "handoff_allowed",
                (
                    "\t} else if (tier == NT01_TIER_FG_UI && !(cid_bit & t->ui_mask)) {\n"
                    "\t\tfor (int c = lsb_first(t->ui_mask); c >= 0; c = lsb_next(t->ui_mask, c)) {\n"
                    "\t\t\tprocessor_t p = processor_array[c];\n"
                    "\t\t\tif (p != PROCESSOR_NULL &&\n"
                    "\t\t\t    (p->state == PROCESSOR_IDLE || p->current_pri < pri ||\n"
                    "\t\t\t     (p->current_pri < 60 && p->active_thread != THREAD_NULL &&\n"
                    "\t\t\t      nt01_thread_tier(p->active_thread) != NT01_TIER_FG_UI))) {\n"
                    "\t\t\t\treturn false;\n"
                    "\t\t\t}\n"
                    "\t\t}\n"
                ),
                (
                    "\t} else if (tier == NT01_TIER_FG_UI && !(cid_bit & t->ui_mask)) {\n"
                    "\t\tint ur = nt01_ui_rank(thread);\n"
                    "\t\tfor (int c = lsb_first(t->ui_mask); c >= 0; c = lsb_next(t->ui_mask, c)) {\n"
                    "\t\t\tprocessor_t p = processor_array[c];\n"
                    "\t\t\tif (p != PROCESSOR_NULL &&\n"
                    "\t\t\t    (p->state == PROCESSOR_IDLE || p->current_pri < pri ||\n"
                    "\t\t\t     (p->current_pri < 60 && p->active_thread != THREAD_NULL &&\n"
                    "\t\t\t      nt01_ui_rank(p->active_thread) < ur))) {\n"
                    "\t\t\t\treturn false;\n"
                    "\t\t\t}\n"
                    "\t\t}\n"
                ),
            ),
        ]
        for pname, ptarget, prepl in sp_launch_iso_patches:
            cnt = sp_txt.count(ptarget)
            if cnt != 1:
                raise SystemExit(f"Unexpected sched_prim.c {pname} target count: {cnt}")
            sp_txt = sp_txt.replace(ptarget, prepl, 1)

        sp_c.write_text(sp_txt)
        xnu_perf_objs["sched_prim.o"] = compile_xnu_json(
            sp_json,
            sp_c,
            relink / "sched_prim.o",
            [],
        )

    # 6i. Stage and compile XNU osfmk/ipc/mach_msg.c with opt-in audiomxd->launchd rate limiter
    mm_src = xnu_src / "osfmk/ipc/mach_msg.c"
    mm_json = xobj / "osfmk/DEVELOPMENT/mach_msg.o.json"
    if mm_src.exists() and mm_json.exists():
        mm_c = relink / "xnu-amx/osfmk/ipc/mach_msg.c"
        mm_c.parent.mkdir(parents=True, exist_ok=True)
        mm_txt = mm_src.read_text()
        mm_decl_target = "mach_msg_return_t\nmach_msg2_trap(\n\tstruct mach_msg2_trap_args *args)"
        mm_decl_repl = (
            "void *nt01_amx_task;\n"
            "extern void nt01_amx_on_launchd_send(uint32_t msg_id, uint64_t user_data, uint32_t send_size);\n\n"
            + mm_decl_target
        )
        if mm_txt.count(mm_decl_target) != 1:
            raise SystemExit(f"Unexpected mach_msg.c decl target count: {mm_txt.count(mm_decl_target)}")
        mm_txt = mm_txt.replace(mm_decl_target, mm_decl_repl, 1)

        mm_cont_target = (
            "void\n"
            "mach_msg_receive_continue(void)\n"
            "{\n"
            "\tmach_msg_return_t mr;\n\n"
            "\tipc_port_thread_group_unblocked();\n\n"
            "\tmr = mach_msg_receive_results(NULL);\n"
            "\tif (sheng_sb_wait_target()) {\n"
            "\t\tsheng_sb_wait_hook(3, thread_tid(current_thread()), 0, -1, mr);\n"
            "\t}\n"
            "\tthread_syscall_return(mr);"
        )
        mm_cont_repl = (
            "extern volatile uint32_t nt01_dprof_active;\n"
            "extern int nt01_dprof_ipc_wanted(void);\n"
            "extern void nt01_dprof_ipc_enter(uint64_t tid, int peer_pid, uint32_t msg_id, uint32_t kind);\n"
            "extern void nt01_dprof_ipc_exit(uint64_t tid, int mr, int is_main);\n"
            "extern uint64_t mach_absolute_time(void);\n\n"
            "void\n"
            "mach_msg_receive_continue(void)\n"
            "{\n"
            "\tmach_msg_return_t mr;\n\n"
            "\tipc_port_thread_group_unblocked();\n\n"
            "\tmr = mach_msg_receive_results(NULL);\n"
            "\tif (sheng_sb_wait_target()) {\n"
            "\t\tsheng_sb_wait_hook(3, thread_tid(current_thread()), 0, -1, mr);\n"
            "\t}\n"
            "\tif (__improbable(os_atomic_load(&nt01_dprof_active, relaxed) != 0u)) {\n"
            "\t\tnt01_dprof_ipc_exit(thread_tid(current_thread()), (int)mr,\n"
            "\t\t    (thread_get_tag(current_thread()) & THREAD_TAG_MAINTHREAD) != 0);\n"
            "\t}\n"
            "\tthread_syscall_return(mr);"
        )
        if mm_txt.count(mm_cont_target) != 1:
            raise SystemExit(f"Unexpected mach_msg.c cont target count: {mm_txt.count(mm_cont_target)}")
        mm_txt = mm_txt.replace(mm_cont_target, mm_cont_repl, 1)

        mm_hook_target = "\tmr = ipc_preflight_msg_option64(option64);"
        mm_hook_repl = (
            "\tif (__improbable((option64 & MACH64_SEND_MSG) &&\n"
            "\t    os_atomic_load(&nt01_amx_task, relaxed) == (void *)current_task())) {\n"
            "\t\tconst mach_port_name_t amx_dest = (mach_port_name_t)mr_lp;\n"
            "\t\tipc_port_t amx_port = IP_NULL;\n"
            "\t\tint amx_peer = -1;\n"
            "\t\tif (MACH_PORT_VALID(amx_dest) &&\n"
            "\t\t    ipc_port_translate_send(current_space(), amx_dest, &amx_port) == KERN_SUCCESS) {\n"
            "\t\t\tamx_peer = ip_in_space(amx_port, ipc_space_kernel) ? 0 : ipc_port_get_receiver_task_locked(amx_port, NULL);\n"
            "\t\t\tip_mq_unlock(amx_port);\n"
            "\t\t}\n"
            "\t\tif (amx_peer == 1) {\n"
            "\t\t\tnt01_amx_on_launchd_send((uint32_t)(mv_id >> 32),\n"
            "\t\t\t    (option64 & MACH64_MSG_VECTOR) ? 0ULL : (uint64_t)args->data,\n"
            "\t\t\t    (uint32_t)(mb_ss >> 32));\n"
            "\t\t}\n"
            "\t}\n"
            + mm_hook_target
            + "\n\tbool _dprof_ipc_go = false;\n"
            "\tint _dprof_peer = -1;\n"
            "\tuint32_t _dprof_msgid = 0u, _dprof_kind = 0u;\n"
            "\tif (__improbable(os_atomic_load(&nt01_dprof_active, relaxed) != 0u &&\n"
            "\t    (option64 & MACH64_RCV_MSG) != 0 &&\n"
            "\t    !((option64 & MACH64_RCV_TIMEOUT) && msg_timeout == 0 && !(option64 & MACH64_SEND_MSG)) &&\n"
            "\t    nt01_dprof_ipc_wanted() != 0)) {\n"
            "\t\t_dprof_ipc_go = true;\n"
            "\t\t_dprof_kind = (option64 & MACH64_SEND_MSG) ? 1u : 2u;\n"
            "\t\t_dprof_msgid = (option64 & MACH64_SEND_MSG) ? (uint32_t)(mv_id >> 32) : 0u;\n"
            "\t\tif (option64 & MACH64_SEND_MSG) {\n"
            "\t\t\tconst mach_port_name_t dp_dest = (mach_port_name_t)mr_lp;\n"
            "\t\t\tipc_port_t dp_port = IP_NULL;\n"
            "\t\t\tif (MACH_PORT_VALID(dp_dest) &&\n"
            "\t\t\t    ipc_port_translate_send(current_space(), dp_dest, &dp_port) == KERN_SUCCESS) {\n"
            "\t\t\t\t_dprof_peer = ip_in_space(dp_port, ipc_space_kernel) ? 0 : ipc_port_get_receiver_task_locked(dp_port, NULL);\n"
            "\t\t\t\tip_mq_unlock(dp_port);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\tnt01_dprof_ipc_enter(thread_tid(current_thread()), _dprof_peer, _dprof_msgid, _dprof_kind);\n"
            "\t}"
        )
        if mm_txt.count(mm_hook_target) != 1:
            raise SystemExit(f"Unexpected mach_msg.c hook target count: {mm_txt.count(mm_hook_target)}")
        mm_txt = mm_txt.replace(mm_hook_target, mm_hook_repl, 1)
        mm_end_target = (
            "\tif (sheng_trace) {\n"
            "\t\tsheng_sb_wait_hook(3, thread_tid(current_thread()), 0, -1, mr);\n"
            "\t}\n"
            "\t/* unblock call is idempotent */\n"
            "\tipc_port_thread_group_unblocked();\n"
            "\treturn mr;"
        )
        mm_end_repl = (
            "\tif (__improbable(_dprof_ipc_go)) {\n"
            "\t\tnt01_dprof_ipc_exit(thread_tid(current_thread()), (int)mr,\n"
            "\t\t    (thread_get_tag(current_thread()) & THREAD_TAG_MAINTHREAD) != 0);\n"
            "\t}\n"
            + mm_end_target
        )
        if mm_txt.count(mm_end_target) != 1:
            raise SystemExit(f"Unexpected mach_msg.c end target count: {mm_txt.count(mm_end_target)}")
        mm_c.write_text(mm_txt.replace(mm_end_target, mm_end_repl, 1))
        xnu_perf_objs["mach_msg.o"] = compile_xnu_json(
            mm_json,
            mm_c,
            relink / "mach_msg.o",
            [],
        )

    # 6j. Stage and compile XNU osfmk/kern/thread_call.c with thread_call_invoke callback profiler (heap-backed)
    tc_src = xnu_src / "osfmk/kern/thread_call.c"
    tc_json = xobj / "osfmk/DEVELOPMENT/thread_call.o.json"
    if tc_src.exists() and tc_json.exists():
        tc_c = relink / "xnu-tcall/osfmk/kern/thread_call.c"
        tc_c.parent.mkdir(parents=True, exist_ok=True)
        tc_txt = tc_src.read_text()
        tc_decl_target = (
            "static void __attribute__((noinline))\n"
            "thread_call_invoke(thread_call_func_t func,"
        )
        tc_decl_repl = (
            "struct nt01_tcall_stats {\n"
            "\tuint64_t func[32];\n"
            "\tuint64_t cnt[32];\n"
            "};\n"
            "struct nt01_tcall_stats *nt01_tcall_stats_ptr;\n\n"
            + tc_decl_target
        )
        if tc_txt.count(tc_decl_target) != 1:
            raise SystemExit(f"Unexpected thread_call.c decl target count: {tc_txt.count(tc_decl_target)}")
        tc_txt = tc_txt.replace(tc_decl_target, tc_decl_repl, 1)

        tc_hook_target = "\t(*func)(param0, param1);"
        tc_hook_repl = (
            "\t{\n"
            "\t\tstruct nt01_tcall_stats *tc = os_atomic_load(&nt01_tcall_stats_ptr, acquire);\n"
            "\t\tif (tc != NULL) {\n"
            "\t\t\tuint64_t fkey = (uint64_t)(uintptr_t)func;\n"
            "\t\t\tunsigned fbase = (unsigned)((fkey * 2654435761ULL) >> 27) & 31u;\n"
            "\t\t\tfor (unsigned p = 0; p < 16u; p++) {\n"
            "\t\t\t\tunsigned si = (fbase + p) & 31u;\n"
            "\t\t\t\tuint64_t cur = os_atomic_load(&tc->func[si], relaxed);\n"
            "\t\t\t\tif (cur == fkey) {\n"
            "\t\t\t\t\tos_atomic_inc(&tc->cnt[si], relaxed);\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tif (cur == 0 && os_atomic_cmpxchg(&tc->func[si], (uint64_t)0, fkey, relaxed)) {\n"
            "\t\t\t\t\tos_atomic_inc(&tc->cnt[si], relaxed);\n"
            "\t\t\t\t\tbreak;\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            + tc_hook_target
        )
        if tc_txt.count(tc_hook_target) != 1:
            raise SystemExit(f"Unexpected thread_call.c hook target count: {tc_txt.count(tc_hook_target)}")
        tc_c.write_text(tc_txt.replace(tc_hook_target, tc_hook_repl, 1))
        xnu_perf_objs["thread_call.o"] = compile_xnu_json(
            tc_json,
            tc_c,
            relink / "thread_call.o",
            [],
        )

    # 6k2. Stage and compile XNU bsd/vfs/kpi_vfs.c with owner-dataprotect=1 create/mkdir hooks
    kpi_vfs_src = xnu_src / "bsd/vfs/kpi_vfs.c"
    kpi_vfs_json = xobj / "bsd/DEVELOPMENT/kpi_vfs.o.json"
    if kpi_vfs_src.exists() and kpi_vfs_json.exists():
        kpi_vfs_c = relink / "xnu-dataprotect/bsd/vfs/kpi_vfs.c"
        kpi_vfs_c.parent.mkdir(parents=True, exist_ok=True)
        kv_txt = kpi_vfs_src.read_text()

        inc_target = "#include <sys/xattr.h>\n"
        inc_repl = "#include <sys/xattr.h>\n#include <sys/dirent.h>\n#include <sys/fcntl.h>\n"
        if kv_txt.count(inc_target) != 1:
            raise SystemExit(f"Unexpected kpi_vfs.c xattr include count: {kv_txt.count(inc_target)}")
        kv_txt = kv_txt.replace(inc_target, inc_repl, 1)

        proto_target = (
            "int\n"
            "VNOP_COMPOUND_OPEN(vnode_t dvp, vnode_t *vpp, struct nameidata *ndp, int32_t flags, int32_t fmode, uint32_t *statusp, struct vnode_attr *vap, vfs_context_t ctx)"
        )
        proto_repl = (
            "static uint32_t native_dataprotect_prepare_create(vnode_t dvp, struct vnode_attr *vap, vfs_context_t ctx, int *had_attr_out);\n"
            "static void native_dataprotect_write_raw_class(vnode_t vp, uint32_t cls, vfs_context_t ctx);\n\n"
            + proto_target
        )
        if kv_txt.count(proto_target) != 1:
            raise SystemExit(f"Unexpected kpi_vfs.c proto target count: {kv_txt.count(proto_target)}")
        kv_txt = kv_txt.replace(proto_target, proto_repl, 1)

        copen_call_target = "\t_err = (*dvp->v_op[vnop_compound_open_desc.vdesc_offset])(&a);"
        copen_call_repl = (
            "\tuint32_t dp_cls = 0;\n"
            "\tint dp_had_attr = 0;\n"
            "\tif (want_create) {\n"
            "\t\tdp_cls = native_dataprotect_prepare_create(dvp, vap, ctx, &dp_had_attr);\n"
            "\t}\n"
            "\t_err = (*dvp->v_op[vnop_compound_open_desc.vdesc_offset])(&a);"
        )
        if kv_txt.count(copen_call_target) != 1:
            raise SystemExit(f"Unexpected kpi_vfs.c compound_open call target count: {kv_txt.count(copen_call_target)}")
        kv_txt = kv_txt.replace(copen_call_target, copen_call_repl, 1)

        copen_post_target = "\tdid_create = (*a.a_status & COMPOUND_OPEN_STATUS_DID_CREATE);"
        copen_post_repl = (
            "\tdid_create = (*a.a_status & COMPOUND_OPEN_STATUS_DID_CREATE);\n"
            "\tif (dp_had_attr) {\n"
            "\t\tif (_err == EKEEPLOOKING) {\n"
            "\t\t\tVATTR_SET(vap, va_dataprotect_class, dp_cls);\n"
            "\t\t} else if (_err == 0) {\n"
            "\t\t\tVATTR_SET_SUPPORTED(vap, va_dataprotect_class);\n"
            "\t\t}\n"
            "\t}\n"
            "\tif (_err == 0 && did_create && vpp != NULL && *vpp != NULLVP && dp_cls != 0) {\n"
            "\t\tnative_dataprotect_write_raw_class(*vpp, dp_cls, ctx);\n"
            "\t}"
        )
        if kv_txt.count(copen_post_target) != 1:
            raise SystemExit(f"Unexpected kpi_vfs.c compound_open post target count: {kv_txt.count(copen_post_target)}")
        kv_txt = kv_txt.replace(copen_post_target, copen_post_repl, 1)

        for desc_name in ("vnop_create_desc", "vnop_mkdir_desc", "vnop_compound_mkdir_desc"):
            op_target = f"\t_err = (*dvp->v_op[{desc_name}.vdesc_offset])(&a);"
            op_repl = (
                "\tint dp_had_attr = 0;\n"
                "\tuint32_t dp_cls = native_dataprotect_prepare_create(dvp, vap, ctx, &dp_had_attr);\n"
                + op_target + "\n"
                "\tif (dp_had_attr && _err == 0) {\n"
                "\t\tVATTR_SET_SUPPORTED(vap, va_dataprotect_class);\n"
                "\t}\n"
                "\tif (_err == 0 && vpp != NULL && *vpp != NULLVP && dp_cls != 0) {\n"
                "\t\tnative_dataprotect_write_raw_class(*vpp, dp_cls, ctx);\n"
                "\t}"
            )
            if kv_txt.count(op_target) != 1:
                raise SystemExit(f"Unexpected kpi_vfs.c {desc_name} target count: {kv_txt.count(op_target)}")
            kv_txt = kv_txt.replace(op_target, op_repl, 1)

        setattr_target = (
            "\tif (vn_setxattr(vp, NATIVE_DATAPROTECT_XATTR, uio, XATTR_NOSECURITY, ctx) == 0) {\n"
            "\t\tVATTR_SET_SUPPORTED(vap, va_dataprotect_class);\n"
            "\t\tVATTR_CLEAR_ACTIVE(vap, va_dataprotect_class);\n"
            "\t}\n"
            "\tuio_free(uio);\n"
            "}"
        )
        setattr_repl = setattr_target + (
            "\n\nstatic uint32_t\n"
            "native_dataprotect_read_raw_class(vnode_t vp, vfs_context_t ctx)\n"
            "{\n"
            "\tuint32_t cls = 0;\n"
            "\tsize_t size = sizeof(cls);\n"
            "\tuio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);\n"
            "\tif (uio == NULL) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tuio_addiov(uio, CAST_USER_ADDR_T(&cls), sizeof(cls));\n"
            "\tif (vn_getxattr(vp, NATIVE_DATAPROTECT_XATTR, uio, &size, XATTR_NOSECURITY, ctx) != 0 || cls == 0 || cls > 7) {\n"
            "\t\tcls = 0;\n"
            "\t}\n"
            "\tuio_free(uio);\n"
            "\treturn cls;\n"
            "}\n\n"
            "static void\n"
            "native_dataprotect_write_raw_class(vnode_t vp, uint32_t cls, vfs_context_t ctx)\n"
            "{\n"
            "\tif (vp == NULLVP || cls == 0 || cls > 7) {\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tuio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_WRITE);\n"
            "\tif (uio == NULL) {\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tuio_addiov(uio, CAST_USER_ADDR_T(&cls), sizeof(cls));\n"
            "\t(void)vn_setxattr(vp, NATIVE_DATAPROTECT_XATTR, uio, XATTR_NOSECURITY, ctx);\n"
            "\tuio_free(uio);\n"
            "}\n\n"
            "static uint32_t\n"
            "native_dataprotect_prepare_create(vnode_t dvp, struct vnode_attr *vap, vfs_context_t ctx, int *had_attr_out)\n"
            "{\n"
            "\tif (had_attr_out != NULL) {\n"
            "\t\t*had_attr_out = 0;\n"
            "\t}\n"
            "\tif (vap == NULL || dvp == NULLVP || !native_dataprotect_emulated(dvp)) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tif (VATTR_IS_ACTIVE(vap, va_dataprotect_class)) {\n"
            "\t\tuint32_t cls = vap->va_dataprotect_class;\n"
            "\t\tif (had_attr_out != NULL) {\n"
            "\t\t\t*had_attr_out = 1;\n"
            "\t\t}\n"
            "\t\tVATTR_CLEAR_ACTIVE(vap, va_dataprotect_class);\n"
            "\t\treturn (cls >= 1 && cls <= 7) ? cls : 0;\n"
            "\t}\n"
            "\treturn native_dataprotect_read_raw_class(dvp, ctx);\n"
            "}"
        )
        setattr_repl += (
            "\n\nstatic void\n"
            "nt01_dump_kb_dir(const char *tag, const char *kind, const char *path, uint32_t max_print, vfs_context_t ctx)\n"
            "{\n"
            "\tvnode_t dvp = NULLVP;\n"
            "\tint err = vnode_lookup(path, 0, &dvp, ctx);\n"
            "\tif (err != 0 || dvp == NULLVP) {\n"
            "\t\tprintf(\"NT01_KBCACHE_DIR tag=%s kind=%s err=%d files=0\\n\", tag, kind, err);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tif (vnode_vtype(dvp) != VDIR) {\n"
            "\t\tvnode_put(dvp);\n"
            "\t\tprintf(\"NT01_KBCACHE_DIR tag=%s kind=%s err=-1 files=0\\n\", tag, kind);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\tchar *buf = kalloc_data(4096, Z_WAITOK);\n"
            "\tif (buf == NULL) {\n"
            "\t\tvnode_put(dvp);\n"
            "\t\tprintf(\"NT01_KBCACHE_DIR tag=%s kind=%s err=12 files=0\\n\", tag, kind);\n"
            "\t\treturn;\n"
            "\t}\n"
            "\toff_t off = 0;\n"
            "\tuint32_t total = 0;\n"
            "\tuint32_t printed = 0;\n"
            "\tint rerr = 0;\n"
            "\tfor (int eof = 0; !eof;) {\n"
            "\t\tuio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_READ);\n"
            "\t\tif (uio == NULL) {\n"
            "\t\t\trerr = ENOMEM;\n"
            "\t\t\tbreak;\n"
            "\t\t}\n"
            "\t\tuio_addiov(uio, CAST_USER_ADDR_T(buf), 4096);\n"
            "\t\tint cnt = 0;\n"
            "\t\trerr = VNOP_READDIR(dvp, uio, 0, &eof, &cnt, ctx);\n"
            "\t\tsize_t got = 4096u - (size_t)uio_resid(uio);\n"
            "\t\toff = uio_offset(uio);\n"
            "\t\tuio_free(uio);\n"
            "\t\tif (rerr != 0 || got == 0u) {\n"
            "\t\t\tbreak;\n"
            "\t\t}\n"
            "\t\tfor (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {\n"
            "\t\t\tconst struct dirent *d = (const struct dirent *)(buf + at);\n"
            "\t\t\tif (d->d_reclen == 0) {\n"
            "\t\t\t\teof = 1;\n"
            "\t\t\t\tbreak;\n"
            "\t\t\t}\n"
            "\t\t\tat += d->d_reclen;\n"
            "\t\t\tif (d->d_ino == 0 || (d->d_namlen == 1 && d->d_name[0] == '.') ||\n"
            "\t\t\t    (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.')) {\n"
            "\t\t\t\tcontinue;\n"
            "\t\t\t}\n"
            "\t\t\tif (printed < max_print) {\n"
            "\t\t\t\tprintf(\"NT01_KBCACHE_ENT tag=%s kind=%s idx=%u type=%u name=%.*s\\n\",\n"
            "\t\t\t\t    tag, kind, total, (unsigned)d->d_type, (int)d->d_namlen, d->d_name);\n"
            "\t\t\t\tprinted++;\n"
            "\t\t\t}\n"
            "\t\t\ttotal++;\n"
            "\t\t}\n"
            "\t}\n"
            "\tkfree_data(buf, 4096);\n"
            "\tvnode_put(dvp);\n"
            "\tprintf(\"NT01_KBCACHE_DIR tag=%s kind=%s err=%d files=%u\\n\", tag, kind, rerr, total);\n"
            "}\n\n"
            "void\n"
            "nt01_dump_kb_cache(const char *tag)\n"
            "{\n"
            "\tvfs_context_t ctx = vfs_context_kernel();\n"
            "\tif (tag == NULL) {\n"
            "\t\ttag = \"?\";\n"
            "\t}\n"
            "\tchar vbuf[64];\n"
            "\tvbuf[0] = '\\0';\n"
            "\tint got = 0;\n"
            "\tvnode_t vp = NULLVP;\n"
            "\tint verr = vnode_open(\"/private/var/mobile/Library/Caches/com.apple.keyboards/version\", FREAD, 0, 0, &vp, ctx);\n"
            "\tif (verr == 0 && vp != NULLVP) {\n"
            "\t\tint resid = 63;\n"
            "\t\tverr = vn_rdwr(UIO_READ, vp, (caddr_t)vbuf, 63, (off_t)0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));\n"
            "\t\tif (verr == 0 && resid >= 0 && resid <= 63) {\n"
            "\t\t\tgot = 63 - resid;\n"
            "\t\t\tvbuf[got] = '\\0';\n"
            "\t\t\tfor (int i = 0; i < got; ++i) {\n"
            "\t\t\t\tunsigned char ch = (unsigned char)vbuf[i];\n"
            "\t\t\t\tif (ch < 0x20u || ch >= 0x7fu) {\n"
            "\t\t\t\t\tvbuf[i] = '?';\n"
            "\t\t\t\t}\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\t(void)vnode_close(vp, FREAD, ctx);\n"
            "\t}\n"
            "\tprintf(\"NT01_KBCACHE_VER tag=%s err=%d got=%d val='%s'\\n\", tag, verr, got, vbuf);\n"
            "\tvnode_t pvp = NULLVP;\n"
            "\tint perr = vnode_lookup(\"/private/var/mobile/Library/Caches/com.apple.keyboards/images/7666446673599090121205907\", 0, &pvp, ctx);\n"
            "\tif (perr == 0 && pvp != NULLVP) {\n"
            "\t\tvnode_put(pvp);\n"
            "\t}\n"
            "\tprintf(\"NT01_KBCACHE_PROBE tag=%s r15_err=%d\\n\", tag, perr);\n"
            "\tnt01_dump_kb_dir(tag, \"top\", \"/private/var/mobile/Library/Caches/com.apple.keyboards\", 8u, ctx);\n"
            "\tnt01_dump_kb_dir(tag, \"images\", \"/private/var/mobile/Library/Caches/com.apple.keyboards/images\", 12u, ctx);\n"
            "}"
        )
        if kv_txt.count(setattr_target) != 1:
            raise SystemExit(f"Unexpected kpi_vfs.c setattr target count: {kv_txt.count(setattr_target)}")
        kv_txt = kv_txt.replace(setattr_target, setattr_repl, 1)

        kpi_vfs_c.write_text(kv_txt)
        xnu_perf_objs["kpi_vfs.o"] = compile_xnu_json(
            kpi_vfs_json,
            kpi_vfs_c,
            relink / "kpi_vfs.o",
            [],
        )

    # 6k3. Stage and compile XNU VFS unified root union volume identity (native_union_identity)
    uvol_dir = relink / "xnu-union-vol/bsd/vfs"
    uvol_dir.mkdir(parents=True, exist_ok=True)
    vfs_patches = [
        (
            "bsd/vfs/vfs_subr.c",
            xobj / "bsd/DEVELOPMENT/vfs_subr.o.json",
            "vfs_subr.o",
            [
                (
                    "bool\nvnode_isappendonly(vnode_t vp)\n{\n\treturn os_atomic_load(&vp->v_ext_flag, relaxed) & VE_APPENDONLY;\n}",
                    "bool\nvnode_isappendonly(vnode_t vp)\n{\n\treturn os_atomic_load(&vp->v_ext_flag, relaxed) & VE_APPENDONLY;\n}\n\n"
                    "mount_t\n"
                    "native_union_identity(mount_t mp)\n"
                    "{\n"
                    "\tmount_t top = rootvnode != NULLVP ? rootvnode->v_mount : NULL;\n"
                    "\tif (mp != NULL && top != NULL && top != mp && (top->mnt_flag & MNT_UNION) &&\n"
                    "\t    top->mnt_vnodecovered != NULLVP && top->mnt_vnodecovered->v_mount == mp &&\n"
                    "\t    (mp->mnt_flag & MNT_ROOTFS)) {\n"
                    "\t\treturn top;\n"
                    "\t}\n"
                    "\treturn mp;\n"
                    "}",
                ),
            ],
        ),
        (
            "bsd/vfs/vfs_syscalls.c",
            xobj / "bsd/DEVELOPMENT/vfs_syscalls.o.json",
            "vfs_syscalls.o",
            [
                (
                    "/* ARGSUSED */\nint\nstatfs(proc_t p, struct statfs_args *uap, __unused int32_t *retval)",
                    "extern mount_t native_union_identity(mount_t mp);\n\n"
                    "/* ARGSUSED */\nint\nstatfs(proc_t p, struct statfs_args *uap, __unused int32_t *retval)",
                ),
                (
                    "\tvp = nd.ni_vp;\n\tmp = vp->v_mount;\n\tnameidone(&nd);\n\n\terror = statfs_internal(p, mp, uap->buf);",
                    "\tvp = nd.ni_vp;\n\tmp = native_union_identity(vp->v_mount);\n\tnameidone(&nd);\n\n\terror = statfs_internal(p, mp, uap->buf);",
                ),
                (
                    "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = vp->v_mount;\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out_vnode;",
                    "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = native_union_identity(vp->v_mount);\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out_vnode;",
                ),
                (
                    "#if !XNU_TARGET_OS_OSX\n\tif ((mp->mnt_flag & MNT_UNION) && mp->mnt_vnodecovered != NULLVP && (mp->mnt_vnodecovered->v_flag & VROOT) &&\n\t    (mp->mnt_vnodecovered->v_mount->mnt_flag & MNT_ROOTFS)) {\n\t\tsfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;\n\t}\n#endif",
                    "#if 0 /* replaced by native_union_identity */\n\tif ((mp->mnt_flag & MNT_UNION) && mp->mnt_vnodecovered != NULLVP && (mp->mnt_vnodecovered->v_flag & VROOT) &&\n\t    (mp->mnt_vnodecovered->v_mount->mnt_flag & MNT_ROOTFS)) {\n\t\tsfs->f_fsid = mp->mnt_vnodecovered->v_mount->mnt_vfsstat.f_fsid;\n\t}\n#endif",
                ),
                (
                    "\tvp = ndp->ni_vp;\n\tmp = vp->v_mount;\n\tnameidone(ndp);",
                    "\tvp = ndp->ni_vp;\n\tmp = native_union_identity(vp->v_mount);\n\tnameidone(ndp);",
                ),
                (
                    "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = vp->v_mount;\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out;\n\t}",
                    "\tAUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);\n\n\tmp = native_union_identity(vp->v_mount);\n\tif (!mp) {\n\t\terror = EBADF;\n\t\tgoto out;\n\t}",
                ),
                (
                    "getfsstat_callback(mount_t mp, void * arg)\n{\n\tstruct getfsstat_struct *fstp = (struct getfsstat_struct *)arg;\n\tstruct vfsstatfs *sp;\n\tint error, my_size;\n\tvfs_context_t ctx = vfs_context_current();\n\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
                    "getfsstat_callback(mount_t mp, void * arg)\n{\n\tstruct getfsstat_struct *fstp = (struct getfsstat_struct *)arg;\n\tstruct vfsstatfs *sp;\n\tint error, my_size;\n\tvfs_context_t ctx = vfs_context_current();\n\n\tif (native_union_identity(mp) != mp) {\n\t\treturn VFS_RETURNED;\n\t}\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
                ),
                (
                    "getfsstat64_callback(mount_t mp, void * arg)\n{\n\tstruct getfsstat_struct *fstp = (struct getfsstat_struct *)arg;\n\tstruct vfsstatfs *sp;\n\tstruct statfs64 sfs;\n\tint error;\n\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
                    "getfsstat64_callback(mount_t mp, void * arg)\n{\n\tstruct getfsstat_struct *fstp = (struct getfsstat_struct *)arg;\n\tstruct vfsstatfs *sp;\n\tstruct statfs64 sfs;\n\tint error;\n\n\tif (native_union_identity(mp) != mp) {\n\t\treturn VFS_RETURNED;\n\t}\n\tif (fstp->sfsp && fstp->count < fstp->maxcount) {",
                ),
            ],
        ),
        (
            "bsd/vfs/vfs_vnops.c",
            xobj / "bsd/DEVELOPMENT/vfs_vnops.o.json",
            "vfs_vnops.o",
            [
                (
                    "#include <IOKit/IOBSD.h>\n#include <libkern/section_keywords.h>",
                    "#include <IOKit/IOBSD.h>\n#include <libkern/section_keywords.h>\nextern mount_t native_union_identity(mount_t mp);",
                ),
                (
                    "\tif (isstat64 != 0) {\n\t\tsb64->st_dev = va.va_fsid;\n\t\tsb64->st_ino = (ino64_t)va.va_fileid;\n\t} else {\n\t\tsb->st_dev = va.va_fsid;\n\t\tsb->st_ino = (ino_t)va.va_fileid;\n\t}",
                    "\tif (isstat64 != 0) {\n\t\tsb64->st_dev = va.va_fsid;\n\t\tsb64->st_ino = (ino64_t)va.va_fileid;\n\t} else {\n\t\tsb->st_dev = va.va_fsid;\n\t\tsb->st_ino = (ino_t)va.va_fileid;\n\t}\n"
                    "\tif (native_union_identity(vp->v_mount) != vp->v_mount) {\n"
                    "\t\tdev_t root_dev = native_union_identity(vp->v_mount)->mnt_vfsstat.f_fsid.val[0];\n"
                    "\t\tif (isstat64 != 0) {\n"
                    "\t\t\tsb64->st_dev = root_dev;\n"
                    "\t\t} else {\n"
                    "\t\t\tsb->st_dev = root_dev;\n"
                    "\t\t}\n"
                    "\t}",
                ),
            ],
        ),
        (
            "bsd/vfs/vfs_attrlist.c",
            xobj / "bsd/DEVELOPMENT/vfs_attrlist.o.json",
            "vfs_attrlist.o",
            [
                (
                    "attrlist_pack_variable(struct _attrlist_buf *ab, const void *source, ssize_t count)\n{\n\tattrlist_pack_variable2(ab, source, count, NULL, 0);\n}",
                    "attrlist_pack_variable(struct _attrlist_buf *ab, const void *source, ssize_t count)\n{\n\tattrlist_pack_variable2(ab, source, count, NULL, 0);\n}\n\nextern mount_t native_union_identity(mount_t mp);",
                ),
                (
                    "\tif (!mnt || mnt == dead_mountp) {\n\t\t/* This condition can only be true for fgetattrlist */\n\t\terror = EBADF;\n\t\tVFS_DEBUG(ctx, vp, \"ATTRLIST - ERROR: volume attributes requested on dead mount.\");\n\t\tgoto out;\n\t}",
                    "\tif (!mnt || mnt == dead_mountp) {\n\t\t/* This condition can only be true for fgetattrlist */\n\t\terror = EBADF;\n\t\tVFS_DEBUG(ctx, vp, \"ATTRLIST - ERROR: volume attributes requested on dead mount.\");\n\t\tgoto out;\n\t}\n\tmnt = native_union_identity(mnt);",
                ),
                (
                    "\tif (!vnode_isvroot(vp)) {\n\t\tif (mnt != NULL) {",
                    "\tif (!vnode_isvroot(vp) || vp->v_mount != mnt) {\n\t\tif (mnt != NULL) {",
                ),
                (
                    "\t\tif (mp) { /* caller needs real devid */\n\t\t\tATTR_PACK4((*abp),\n\t\t\t    mp->mnt_vfsstat.f_fsid.val[0]);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_DEVID;",
                    "\t\tif (mp) { /* caller needs real devid */\n\t\t\tATTR_PACK4((*abp),\n\t\t\t    mp->mnt_vfsstat.f_fsid.val[0]);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_DEVID;\n"
                    "\t\t} else if (vp && native_union_identity(vp->v_mount) != vp->v_mount) {\n"
                    "\t\t\tATTR_PACK4((*abp), native_union_identity(vp->v_mount)->mnt_vfsstat.f_fsid.val[0]);\n"
                    "\t\t\tabp->actual.commonattr |= ATTR_CMN_DEVID;",
                ),
                (
                    "\t\tif (mp) { /* caller needs real fsid */\n\t\t\tATTR_PACK8((*abp),\n\t\t\t    mp->mnt_vfsstat.f_fsid);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_FSID;",
                    "\t\tif (mp) { /* caller needs real fsid */\n\t\t\tATTR_PACK8((*abp),\n\t\t\t    mp->mnt_vfsstat.f_fsid);\n\t\t\tabp->actual.commonattr |= ATTR_CMN_FSID;\n"
                    "\t\t} else if (vp && native_union_identity(vp->v_mount) != vp->v_mount) {\n"
                    "\t\t\tATTR_PACK8((*abp), native_union_identity(vp->v_mount)->mnt_vfsstat.f_fsid);\n"
                    "\t\t\tabp->actual.commonattr |= ATTR_CMN_FSID;",
                ),
            ],
        ),
    ]
    for rel_src, json_path, obj_name, replacements in vfs_patches:
        orig_path = xnu_src / rel_src
        if orig_path.exists() and json_path.exists():
            txt = orig_path.read_text()
            for idx, (target, repl) in enumerate(replacements):
                cnt = txt.count(target)
                if cnt != 1:
                    raise SystemExit(f"Unexpected {rel_src} target[{idx}] count: {cnt}")
                txt = txt.replace(target, repl, 1)
            staged_c = relink / "xnu-union-vol" / rel_src
            staged_c.parent.mkdir(parents=True, exist_ok=True)
            staged_c.write_text(txt)
            xnu_perf_objs[obj_name] = compile_xnu_json(
                json_path,
                staged_c,
                relink / obj_name,
                [],
            )

    # 6k4. Stage and compile 4-way EL1 pager timers (shared_region_pager + vnode_pager)
    el1xray_patches = [
        (
            "osfmk/vm/vm_shared_region_pager.c",
            xobj / "osfmk/DEVELOPMENT/vm_shared_region_pager.o.json",
            "vm_shared_region_pager.o",
            [
                (
                    "int shared_region_pager_data_request_debug = 0;\n"
                    "kern_return_t\n"
                    "shared_region_pager_data_request(\n"
                    "\tmemory_object_t         mem_obj,\n"
                    "\tmemory_object_offset_t  offset,\n"
                    "\tmemory_object_cluster_size_t            length,\n"
                    "#if !DEBUG\n"
                    "\t__unused\n"
                    "#endif\n"
                    "\tvm_prot_t               protection_required,\n"
                    "\tmemory_object_fault_info_t mo_fault_info)",
                    "extern uint64_t mach_absolute_time(void);\n"
                    "volatile uint64_t nt01_srp_calls = 0;\n"
                    "volatile uint64_t nt01_srp_pages = 0;\n"
                    "volatile uint64_t nt01_srp_ticks = 0;\n\n"
                    "int shared_region_pager_data_request_debug = 0;\n"
                    "static kern_return_t\n"
                    "nt01_srp_data_request_orig(\n"
                    "\tmemory_object_t         mem_obj,\n"
                    "\tmemory_object_offset_t  offset,\n"
                    "\tmemory_object_cluster_size_t            length,\n"
                    "#if !DEBUG\n"
                    "\t__unused\n"
                    "#endif\n"
                    "\tvm_prot_t               protection_required,\n"
                    "\tmemory_object_fault_info_t mo_fault_info)",
                ),
                (
                    "\tif (src_top_object != VM_OBJECT_NULL) {\n"
                    "\t\tvm_object_deallocate(src_top_object);\n"
                    "\t}\n"
                    "\treturn retval;\n"
                    "}\n\n"
                    "/*\n"
                    " * shared_region_pager_reference()",
                    "\tif (src_top_object != VM_OBJECT_NULL) {\n"
                    "\t\tvm_object_deallocate(src_top_object);\n"
                    "\t}\n"
                    "\treturn retval;\n"
                    "}\n\n"
                    "kern_return_t\n"
                    "shared_region_pager_data_request(\n"
                    "\tmemory_object_t         mem_obj,\n"
                    "\tmemory_object_offset_t  offset,\n"
                    "\tmemory_object_cluster_size_t            length,\n"
                    "\tvm_prot_t               protection_required,\n"
                    "\tmemory_object_fault_info_t mo_fault_info)\n"
                    "{\n"
                    "\tconst uint64_t _t0 = mach_absolute_time();\n"
                    "\tconst kern_return_t _kr = nt01_srp_data_request_orig(mem_obj, offset, length, protection_required, mo_fault_info);\n"
                    "\tconst uint64_t _dt = mach_absolute_time() - _t0;\n"
                    "\t__atomic_fetch_add(&nt01_srp_calls, 1ULL, __ATOMIC_RELAXED);\n"
                    "\t__atomic_fetch_add(&nt01_srp_pages, (uint64_t)(length >> PAGE_SHIFT), __ATOMIC_RELAXED);\n"
                    "\t__atomic_fetch_add(&nt01_srp_ticks, _dt, __ATOMIC_RELAXED);\n"
                    "\treturn _kr;\n"
                    "}\n\n"
                    "/*\n"
                    " * shared_region_pager_reference()",
                ),
            ],
        ),
        (
            "osfmk/vm/bsd_vm.c",
            xobj / "osfmk/DEVELOPMENT/bsd_vm.o.json",
            "bsd_vm.o",
            [
                (
                    "kern_return_t\n"
                    "vnode_pager_data_request(",
                    "extern uint64_t mach_absolute_time(void);\n"
                    "volatile uint64_t nt01_vn_calls = 0;\n"
                    "volatile uint64_t nt01_vn_pages = 0;\n"
                    "volatile uint64_t nt01_vn_ticks = 0;\n\n"
                    "kern_return_t\n"
                    "vnode_pager_data_request(",
                ),
                (
                    "\treturn vnode_pager_cluster_read(vnode_object, base_offset, offset, io_streaming, size);\n"
                    "}",
                    "\tconst uint64_t _t0 = mach_absolute_time();\n"
                    "\tconst kern_return_t _kr = vnode_pager_cluster_read(vnode_object, base_offset, offset, io_streaming, size);\n"
                    "\tconst uint64_t _dt = mach_absolute_time() - _t0;\n"
                    "\t__atomic_fetch_add(&nt01_vn_calls, 1ULL, __ATOMIC_RELAXED);\n"
                    "\t__atomic_fetch_add(&nt01_vn_pages, (uint64_t)(size >> PAGE_SHIFT), __ATOMIC_RELAXED);\n"
                    "\t__atomic_fetch_add(&nt01_vn_ticks, _dt, __ATOMIC_RELAXED);\n"
                    "\treturn _kr;\n"
                    "}",
                ),
            ],
        ),
    ]
    for rel_src, json_path, obj_name, replacements in el1xray_patches:
        orig_path = xnu_src / rel_src
        if orig_path.exists() and json_path.exists():
            if obj_name in xnu_perf_objs:
                raise SystemExit(f"Collision in xnu_perf_objs for {obj_name}")
            txt = orig_path.read_text()
            for idx, (target, repl) in enumerate(replacements):
                cnt = txt.count(target)
                if cnt != 1:
                    raise SystemExit(f"Unexpected {rel_src} el1xray target[{idx}] count: {cnt}")
                txt = txt.replace(target, repl, 1)
            staged_c = relink / "xnu-el1xray" / rel_src
            staged_c.parent.mkdir(parents=True, exist_ok=True)
            staged_c.write_text(txt)
            xnu_perf_objs[obj_name] = compile_xnu_json(
                json_path,
                staged_c,
                relink / obj_name,
                [f"-I{sr_hdr_root}"] if sr_hdr_root is not None else [],
            )

    # 6k5. Stage and compile deep profiler XNU hooks (ast.c, systemcalls.c, vnode_pager.c)
    dprof_patches = [
        (
            "osfmk/kern/ast.c",
            xobj / "osfmk/DEVELOPMENT/ast.o.json",
            "ast.o",
            [
                (
                    "#include <mach/policy.h>",
                    "#include <mach/policy.h>\n\n"
                    "extern volatile uint32_t nt01_dprof_active;\n"
                    "extern void nt01_dprof_on_ast(thread_t th, task_t task, int is_main, int cpu);",
                ),
                (
                    "\tml_set_interrupts_enabled(TRUE);\n\n"
                    "\thandle_user_asts_interrupts_enabled(reasons, thread, task);\n\n"
                    "\tspl_t s = splsched();",
                    "\tml_set_interrupts_enabled(TRUE);\n\n"
                    "\thandle_user_asts_interrupts_enabled(reasons, thread, task);\n"
                    "\tif (__improbable(os_atomic_load(&nt01_dprof_active, relaxed) != 0u)) {\n"
                    "\t\tnt01_dprof_on_ast(thread, task,\n"
                    "\t\t    (thread_get_tag(thread) & THREAD_TAG_MAINTHREAD) != 0,\n"
                    "\t\t    cpu_number());\n"
                    "\t}\n\n"
                    "\tspl_t s = splsched();",
                ),
            ],
        ),
        (
            "bsd/dev/arm/systemcalls.c",
            xobj / "bsd/DEVELOPMENT/systemcalls.o.json",
            "systemcalls.o",
            [
                (
                    "extern void\nunix_syscall(",
                    "extern volatile uint32_t nt01_dprof_active;\n"
                    "extern volatile uint32_t nt01_kb_trace;\n"
                    "extern uint64_t mach_absolute_time(void);\n"
                    "extern void nt01_dprof_on_syscall(void *proc, int code, uint64_t dur_ticks, uint64_t a0, uint64_t a1, int err, int is_main);\n"
                    "extern void nt01_kb_trace_syscall(void *proc, int code, uint64_t a0, uint64_t a1, int err);\n\n"
                    "extern void\nunix_syscall(",
                ),
                (
                    "\tAUDIT_SYSCALL_ENTER(code, proc, uthread);\n"
                    "\terror = (*(callp->sy_call))(proc, &uthread->uu_arg[0], &(uthread->uu_rval[0]));\n"
                    "\tAUDIT_SYSCALL_EXIT(code, proc, uthread, error);",
                    "\tAUDIT_SYSCALL_ENTER(code, proc, uthread);\n"
                    "\tconst bool _dprof_sc = __improbable(__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED) != 0u);\n"
                    "\tconst uint64_t _dprof_sc_t0 = _dprof_sc ? mach_absolute_time() : 0ULL;\n"
                    "\terror = (*(callp->sy_call))(proc, &uthread->uu_arg[0], &(uthread->uu_rval[0]));\n"
                    "\tif (__improbable(__atomic_load_n(&nt01_kb_trace, __ATOMIC_RELAXED) != 0u)) {\n"
                    "\t\tif (code == 5 || code == 10 || code == 128 || code == 136 || code == 137 ||\n"
                    "\t\t    code == 398 || code == 463 || code == 464 || code == 472) {\n"
                    "\t\t\tnt01_kb_trace_syscall(proc, code,\n"
                    "\t\t\t    (uint64_t)uthread->uu_arg[0], (uint64_t)uthread->uu_arg[1], error);\n"
                    "\t\t}\n"
                    "\t}\n"
                    "\tif (_dprof_sc) {\n"
                    "\t\tnt01_dprof_on_syscall(proc, code, mach_absolute_time() - _dprof_sc_t0,\n"
                    "\t\t    (uint64_t)uthread->uu_arg[0], (uint64_t)uthread->uu_arg[1], error,\n"
                    "\t\t    (thread_get_tag(thread_act) & THREAD_TAG_MAINTHREAD) != 0);\n"
                    "\t}\n"
                    "\tAUDIT_SYSCALL_EXIT(code, proc, uthread, error);",
                ),
            ],
        ),
        (
            "bsd/vm/vnode_pager.c",
            xobj / "bsd/DEVELOPMENT/vnode_pager.o.json",
            "vnode_pager.o",
            [
                (
                    "pager_return_t\n"
                    "vnode_pagein(\n"
                    "\tstruct vnode            *vp,\n"
                    "\tupl_t                   upl,\n"
                    "\tupl_offset_t            upl_offset,\n"
                    "\tvm_object_offset_t      f_offset,\n"
                    "\tupl_size_t              size,\n"
                    "\tint                     flags,\n"
                    "\tint                     *errorp)",
                    "extern volatile uint32_t nt01_dprof_active;\n"
                    "extern uint64_t mach_absolute_time(void);\n"
                    "extern void nt01_dprof_on_pagein(const char *parent, const char *name, uint32_t pages, uint64_t dur_ticks);\n\n"
                    "static pager_return_t\n"
                    "nt01_vnode_pagein_orig(\n"
                    "\tstruct vnode            *vp,\n"
                    "\tupl_t                   upl,\n"
                    "\tupl_offset_t            upl_offset,\n"
                    "\tvm_object_offset_t      f_offset,\n"
                    "\tupl_size_t              size,\n"
                    "\tint                     flags,\n"
                    "\tint                     *errorp)",
                ),
                (
                    "\tif (errorp) {\n"
                    "\t\t*errorp = result;\n"
                    "\t}\n\n"
                    "\treturn error;\n"
                    "}",
                    "\tif (errorp) {\n"
                    "\t\t*errorp = result;\n"
                    "\t}\n\n"
                    "\treturn error;\n"
                    "}\n\n"
                    "pager_return_t\n"
                    "vnode_pagein(\n"
                    "\tstruct vnode            *vp,\n"
                    "\tupl_t                   upl,\n"
                    "\tupl_offset_t            upl_offset,\n"
                    "\tvm_object_offset_t      f_offset,\n"
                    "\tupl_size_t              size,\n"
                    "\tint                     flags,\n"
                    "\tint                     *errorp)\n"
                    "{\n"
                    "\tif (!__improbable(__atomic_load_n(&nt01_dprof_active, __ATOMIC_RELAXED) != 0u) || vp == NULL) {\n"
                    "\t\treturn nt01_vnode_pagein_orig(vp, upl, upl_offset, f_offset, size, flags, errorp);\n"
                    "\t}\n"
                    "\tchar pn[24], vn[48];\n"
                    "\tpn[0] = '\\0';\n"
                    "\tvn[0] = '\\0';\n"
                    "\tvnode_t pvp = NULL;\n"
                    "\tconst char *vname = NULL;\n"
                    "\tvnode_getparent_and_name(vp, &pvp, &vname);\n"
                    "\tif (vname != NULL) {\n"
                    "\t\tstrlcpy(vn, vname, sizeof(vn));\n"
                    "\t\tvnode_putname(vname);\n"
                    "\t}\n"
                    "\tif (pvp != NULL) {\n"
                    "\t\tconst char *pname = vnode_getname(pvp);\n"
                    "\t\tif (pname != NULL) {\n"
                    "\t\t\tstrlcpy(pn, pname, sizeof(pn));\n"
                    "\t\t\tvnode_putname(pname);\n"
                    "\t\t}\n"
                    "\t\tvnode_put(pvp);\n"
                    "\t}\n"
                    "\tconst uint64_t t0 = mach_absolute_time();\n"
                    "\tpager_return_t kr = nt01_vnode_pagein_orig(vp, upl, upl_offset, f_offset, size, flags, errorp);\n"
                    "\tnt01_dprof_on_pagein(pn, vn, (uint32_t)(size >> PAGE_SHIFT), mach_absolute_time() - t0);\n"
                    "\treturn kr;\n"
                    "}",
                ),
            ],
        ),
    ]
    for rel_src, json_path, obj_name, replacements in dprof_patches:
        orig_path = xnu_src / rel_src
        if not orig_path.exists() or not json_path.exists():
            raise SystemExit(f"Missing deep-prof source/json: {orig_path} / {json_path}")
        if obj_name in xnu_perf_objs:
            raise SystemExit(f"Collision in xnu_perf_objs for {obj_name}")
        txt = orig_path.read_text()
        for idx, (target, repl) in enumerate(replacements):
            cnt = txt.count(target)
            if cnt != 1:
                raise SystemExit(f"Unexpected {rel_src} dprof target[{idx}] count: {cnt}")
            txt = txt.replace(target, repl, 1)
        staged_c = relink / "xnu-dprof" / rel_src
        staged_c.parent.mkdir(parents=True, exist_ok=True)
        staged_c.write_text(txt)
        xnu_perf_objs[obj_name] = compile_xnu_json(
            json_path,
            staged_c,
            relink / obj_name,
            [f"-I{sr_hdr_root}"] if sr_hdr_root is not None else [],
        )

    # 6k. Rebuild libArmCpu.a with SMP spinlock & distributor pre-init around GICD SPI-IPI config
    armcpu_src = tree / "drivers/ArmCpu/ArmCpu.cpp"
    armcpu_cmd_json = tree / "build/armcpu/compile-command.json"
    lib_armcpu = None
    if armcpu_src.exists() and armcpu_cmd_json.exists():
        armcpu_dir = relink / "armcpu"
        armcpu_dir.mkdir(parents=True, exist_ok=True)
        armcpu_c = armcpu_dir / "ArmCpu.cpp"
        armcpu_txt = armcpu_src.read_text()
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
        if armcpu_txt.count(spi_cfg_target) != 1:
            raise SystemExit(f"Unexpected ArmCpu spiIpiConfigure count: {armcpu_txt.count(spi_cfg_target)}")
        armcpu_txt = armcpu_txt.replace(spi_cfg_target, spi_cfg_repl, 1)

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
        if armcpu_txt.count(init_dist_target) != 1:
            raise SystemExit(f"Unexpected ArmCpu initDistributor count: {armcpu_txt.count(init_dist_target)}")
        armcpu_c.write_text(armcpu_txt.replace(init_dist_target, init_dist_repl, 1))

        armcpu_tpl = [remap_tok(tok) for tok in json.loads(armcpu_cmd_json.read_text())]
        armcpu_obj = compile_one(
            armcpu_tpl,
            armcpu_c,
            armcpu_dir / "ArmCpu.o",
            [f"-I{tree / 'drivers/ArmCpu'}", "-Wno-error"],
            opt="-O2",
        )
        lib_armcpu = relink / "libArmCpu.a"
        if lib_armcpu.exists():
            lib_armcpu.unlink()
        subprocess.run(["ar", "rcs", str(lib_armcpu), str(armcpu_obj)], env=env_ar, check=True)
        subprocess.run(["ranlib", str(lib_armcpu)], env=env_ar, check=True, stderr=subprocess.DEVNULL)

    if args.xnu_obj is not None:
        qlist_src = (xobj / "link.filelist").read_text().splitlines()
        qlist_rows = []
        for raw_line in qlist_src:
            line = remap_tok(raw_line.strip())
            if not line:
                continue
            p = Path(line) if Path(line).is_absolute() else (xobj / line)
            name = p.name
            if name in ("KernelConfigTables.cpo", "KernelConfigTables.o"):
                qlist_rows.append(str(kcfg_obj))
                qlist_rows.append(str(pmgr_obj))
            elif exec_obj and name in ("kern_exec.o", "bsd__kern__kern_exec.o"):
                qlist_rows.append(str(exec_obj))
            elif iokit_obj and name == "IOUserClient.cpo":
                qlist_rows.append(str(iokit_obj))
            elif name in xnu_perf_objs:
                qlist_rows.append(str(xnu_perf_objs[name]))
                if name == "pe_bootargs.o" and xnu_zba_codec_obj is not None:
                    qlist_rows.append(str(xnu_zba_codec_obj))
                if name == "machine_routines.o" and xnu_qms_obj is not None:
                    qlist_rows.append(str(xnu_qms_obj))
            else:
                qlist_rows.append(str(p))
    else:
        qlist_src = (v6 / "relink/qud.filelist").read_text().splitlines()
        qlist_rows = []
        for line in qlist_src:
            name = Path(line).name
            if name == "KernelConfigTables.o":
                qlist_rows.append(str(kcfg_obj))
            elif name == "Nt01PmgrProvider.o":
                qlist_rows.append(str(pmgr_obj))
            elif exec_obj and name == "bsd__kern__kern_exec.o":
                qlist_rows.append(str(exec_obj))
            elif iokit_obj and name == "IOUserClient.cpo":
                qlist_rows.append(str(iokit_obj))
            elif name in xnu_perf_objs:
                qlist_rows.append(str(xnu_perf_objs[name]))
                if name == "pe_bootargs.o" and xnu_zba_codec_obj is not None:
                    qlist_rows.append(str(xnu_zba_codec_obj))
                if name == "machine_routines.o" and xnu_qms_obj is not None:
                    qlist_rows.append(str(xnu_qms_obj))
            else:
                qlist_rows.append(line)
    qlist = relink / "relink.filelist"
    qlist.write_text("\n".join(qlist_rows) + "\n")

    flags = [remap_tok(x) for x in shlex.split((xobj / ".LDFLAGS").read_text().strip("\0\n "))]
    arch_raw = [remap_tok(x) for x in shlex.split(next(xobj.glob("mach*.link/*.linkarchives")).read_text())]
    arch = [
        x.replace(str(kimi / "clock/libNt01SdeResourceProbe.a"), str(desktop_gmu))
         .replace(str(tree / "build/adreno740/libAdreno740.a"), str(lib_adreno))
         .replace(str(tree / "build/native-legacy-display/libNativeLegacyDisplay.late.a"), str(lib_disp))
         .replace(str(tree / "build/native-hid-input/libNativeHidInput.a"), str(hid_obj))
         .replace(str(tree / "build/sheng-source-storage/libShengSourceStorage.a"), str(lib_storage))
         .replace(str(tree / "build/armcpu/libArmCpu.a"), str(lib_armcpu) if lib_armcpu else str(tree / "build/armcpu/libArmCpu.a"))
        for x in arch_raw
    ]
    if str(desktop_gmu) not in " ".join(arch):
        arch.append(f"-Wl,-force_load,{desktop_gmu}")
    native = relink / "mach.development.bcm2837.unstripped.noctf"
    extra_link = [f"-Wl,-force_load,{qud_archive}"] + ([] if args.xnu_obj else [str(merge / "cold-oz/ktest_expr.o")])
    if qul_archive is not None:
        extra_link.append(f"-Wl,-force_load,{qul_archive}")
    cmd = (
        flags[:-1]
        + ["-filelist", str(qlist), "lastkerneldataconst.o", "lastkernelconstructor.o", "nonlto.o", "version.o", "-o", str(native), flags[-1]]
        + arch
        + extra_link
    )
    with (relink / "link.log").open("w") as log:
        res = subprocess.run(cmd, cwd=xobj, env=dict(os.environ, ZERO_AR_DATE="1", RC_ProjectSourceVersion="12377.121.6"), stdout=log, stderr=log)
        if res.returncode != 0:
            print("LINK FAILED:\n" + (relink / "link.log").read_text()[-2500:])
            raise SystemExit(1)

    kernel_macho = out / "kernel.macho"
    for q in (kernel_macho, out / "kernel.json", out / "kernel.map.json"):
        if q.exists():
            q.unlink()
    pre = [str(inputs / "tools/venv/bin/python3"), *json.loads((inputs / "prelink-args.json").read_text())]
    if args.emit_prelink is not None:
        pre[1] = str(args.emit_prelink.resolve())
    if args.stk_als:
        pre.extend(["--root", "com.apple.driver.AppleHIDALSService"])
    if args.prelinked_kc is not None:
        pre[pre.index("--prelinked") + 1] = str(args.prelinked_kc.resolve())
    if args.early_security_init is not None:
        pre[pre.index("--early-security-init") + 1] = args.early_security_init
    pre[pre.index("--kernel") + 1] = str(native)
    pre[pre.index("--output") + 1] = str(kernel_macho)
    with (relink / "prelink.log").open("w") as log:
        res = subprocess.run(pre, cwd=tree, stdout=log, stderr=log)
        if res.returncode != 0:
            print("PRELINK FAILED:\n" + (relink / "prelink.log").read_text()[-2500:])
            raise SystemExit(1)

    print("prelink tail:")
    print("\n".join((relink / "prelink.log").read_text().splitlines()[-5:]))
    print("sha256:", hashlib.sha256(kernel_macho.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
