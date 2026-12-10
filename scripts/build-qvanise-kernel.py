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
    xobj = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    cwd = xobj / "iokit/DEVELOPMENT"
    sdk = "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS27.0.sdk"
    env_c = dict(os.environ, SDKROOT=sdk)
    env_ar = dict(os.environ, ZERO_AR_DATE="1")

    cxx_disp = json.loads((tree / "build/native-legacy-display/compile-command.json").read_text())
    cxx_hid = json.loads((tree / "build/sheng-source-drivers/NativeHidInput.command.json").read_text())
    cxx_ufs = json.loads((tree / "build/sheng-source-storage/NativeUfs.command.json").read_text())
    old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")
    c_wdp = [tok.replace(old_kimi_prefix, str(kimi)) for tok in json.loads((tree / "build/sheng-source-storage/BootWatchdogPolicy.command.json").read_text())]
    c_bootlog = [tok.replace(old_kimi_prefix, str(kimi)) for tok in json.loads((tree / "build/sheng-source-storage/BootLog.command.json").read_text())]
    c_bsd_txt = (xobj / "bsd/DEVELOPMENT/bsd_init.o.json").read_text().strip().rstrip(",")
    c_bsd = json.loads(c_bsd_txt)["arguments"]
    c_bsd_cwd = Path(json.loads(c_bsd_txt)["directory"])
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
        f"-I{tree}/.cache/xnu-work/osfmk",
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
        f"-I{tree}/.cache/xnu-work/osfmk",
        "-Wno-error",
    ]
    adreno_objs = [
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoPublish.cpp", relink / "NativeAdrenoPublish.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoGpuContext.cpp", relink / "NativeAdrenoGpuContext.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoSubmit.cpp", relink / "NativeAdrenoSubmit.o", adreno_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoSmmuService.cpp", relink / "NativeAdrenoSmmuService.o", adreno_inc, opt="-O2"),
        compile_one(cxx_disp, ksrc / "adreno-nt01/NativeAdrenoMemory.cpp", relink / "NativeAdrenoMemory.o", adreno_inc, opt="-O2"),
        compile_one(
            c_bsd,
            ksrc / "adreno-nt01/ArmSmmu4KContext.c",
            relink / "ArmSmmu4KContext.kit.o",
            [f"-I{ksrc}/adreno-nt01", f"-I{tree}/kits/ArmSmmu4K", f"-I{tree}/.cache/xnu-work/osfmk", "-Wno-error"],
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
    aes_abi = json.loads((ksrc / "scripts/software-aes-24A446.json").read_text())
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
            tree / ".cache/xnu-work/osfmk",
            ksrc / "package",
            tree / "kits/Sm8550Platform",
            ksrc / "wifi/ath12k-include",
            ksrc / "wifi",
        ))
        probe_raw = relink / "WifiProbe.compiled.o"
        probe_obj = relink / "WifiProbe.o"
        probe_cmd = [str(ksrc / "package/WifiProbe.cpp") if x == "__WIFI_SRC__" else
                     str(probe_raw) if x == "__WIFI_OBJ__" else x.replace(old_kimi_prefix, str(kimi)) for x in wifi_base_cmd]
        wifi_cwd = Path(unit["directory"].replace(old_kimi_prefix, str(kimi)))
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
                   str(net_raw) if x == "__WIFI_OBJ__" else x.replace(old_kimi_prefix, str(kimi)) for x in wifi_base_cmd]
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
                    "BluetoothProbe.o", "QcomGlink.o", "QcomQrtr.o", "ShengQrtr.o"],
                   env=env_ar, check=True)
    if args.wifi:
        subprocess.run(["ar", "d", str(lib_disp), "ath12k_reg.o"], env=env_ar, check=True)
    subprocess.run(["ar", "r", str(lib_disp)] + [str(o) for o in disp_objs], env=env_ar, check=True)
    subprocess.run(["ranlib", str(lib_disp)], env=env_ar, check=True, stderr=subprocess.DEVNULL)
    disp_members = subprocess.check_output(["ar", "t", str(lib_disp)], text=True).splitlines()
    for expected in ("NativeAES.late.o", "BluetoothProbe.o", "QcomGlink.o", "QcomQrtr.o", "ShengQrtr.o", "CameraProbe.o", "Nt01CameraTables.o", "Nt01CameraService.late.o"):
        if disp_members.count(expected) != 1:
            raise SystemExit(f"Expected exactly 1 {expected} in {lib_disp}, got {disp_members.count(expected)}")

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
    subprocess.run(
        ["ar", "r", str(lib_storage), str(smmu_obj), str(ufs_transport_obj), str(ufs_late), str(wdp_obj), str(bootlog_obj)],
        env=env_ar,
        check=True,
    )
    subprocess.run(["ranlib", str(lib_storage)], env=env_ar, check=True, stderr=subprocess.DEVNULL)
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
            cmd = next(list(c) for c in report["commands"] if any(x.endswith("/" + source) for x in c))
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
        exec_src_orig = tree / ".cache/xnu-work/bsd/kern/kern_exec.c"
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
        exec_cmd = [x.replace(old_kimi_prefix, str(kimi)) for x in exec_entry["arguments"]]
        exec_cmd[exec_entry["arguments"].index(exec_entry["file"])] = str(exec_src)
        exec_cmd[exec_cmd.index("-o") + 1] = str(exec_obj)
        exec_cmd = ["-Oz" if a == "-O2" else a for a in exec_cmd]
        exec_cmd.extend(["-I", str(ksrc / "wifi"), "-I", str(tree / ".cache/xnu-work/bsd/kern")])
        exec_cwd = Path(exec_entry["directory"].replace(old_kimi_prefix, str(kimi)))
        if not exec_cwd.exists():
            exec_cwd = xobj / "bsd/DEVELOPMENT"
        subprocess.run(exec_cmd, cwd=exec_cwd, env=env_c, check=True)

        iokit_orig_obj = xobj / "iokit/DEVELOPMENT/IOUserClient.cpo"
        iokit_entry = json.loads(iokit_orig_obj.with_suffix(".cpo.json").read_text().strip().rstrip(","))
        iokit_src_orig = Path(iokit_entry["file"].replace(old_kimi_prefix, str(kimi)))
        iokit_src = relink / "IOUserClient.cpp"
        shutil.copy2(iokit_src_orig, iokit_src)
        subprocess.run(["patch", "-p1", "-f", "-i", str(ksrc / "patches/xnu-12377/nt01-wifi/IOUserClient.patch")],
                       cwd=relink, check=True)
        iokit_obj = relink / "IOUserClient.cpo"
        iokit_cmd = [x.replace(old_kimi_prefix, str(kimi)) for x in iokit_entry["arguments"]]
        iokit_cmd[iokit_entry["arguments"].index(iokit_entry["file"])] = str(iokit_src)
        iokit_cmd[iokit_cmd.index("-o") + 1] = str(iokit_obj)
        iokit_cmd.extend(["-I", str(iokit_src_orig.parent)])
        iokit_cwd = Path(iokit_entry["directory"].replace(old_kimi_prefix, str(kimi)))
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
            "osfmk/vm/vm_object_xnu.h",
            "osfmk/vm/vm_protos.h",
            "osfmk/kern/static_if_common.c",
        ]
        for rel in stage_files:
            dst_f = xnu_stage / rel
            dst_f.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(tree / ".cache/xnu-work" / rel, dst_f)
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

        old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")
        perf_units = [
            ("bsd/kern/ubc_subr.c", xobj / "bsd/DEVELOPMENT/ubc_subr.o.json", True),
            ("bsd/kern/mach_loader.c", xobj / "bsd/DEVELOPMENT/mach_loader.o.json", True),
            ("bsd/kern/kern_memorystatus.c", xobj / "bsd/DEVELOPMENT/kern_memorystatus.o.json", True),
            ("bsd/kern/posix_sem.c", xobj / "bsd/DEVELOPMENT/posix_sem.o.json", True),
            ("bsd/miscfs/bindfs/bind_vfsops.c", xobj / "bsd/DEVELOPMENT/bind_vfsops.o.json", False),
            ("osfmk/vm/vm_fault.c", xobj / "osfmk/DEVELOPMENT/vm_fault.o.json", False),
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
                elif old_kimi_prefix in tok:
                    tok = tok.replace(old_kimi_prefix, str(kimi))
                clean.append(tok)
            first_inc = next((idx for idx, a in enumerate(clean) if a.startswith("-I")), len(clean))
            inj = [f"-I{xnu_stage / 'bsd'}", f"-I{xnu_stage / 'osfmk'}"]
            if add_bsd_kern_inc:
                inj.append(f"-I{tree / '.cache/xnu-work/bsd/kern'}")
            inj.append("-Wno-error")
            final_cmd = clean[:first_inc] + inj + clean[first_inc:]
            res = subprocess.run(final_cmd, cwd=jpath.parent, env=env_c, capture_output=True, text=True)
            if res.returncode != 0:
                print(f"FAILED compiling {rel}: rc={res.returncode}\n{res.stderr[-3000:]}")
                raise SystemExit(1)
            xnu_perf_objs[out_o.name] = out_o

    # 6c. Reduce _nt01_gmu_start_thread wait from 15.0s (300*50ms) to 0.5s (10*50ms); real readiness polling is in GpuCxPower.inc (NT01_GMU_GATE)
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
            shutil.copy2(tree / ".cache/xnu-work" / rel, dst_f)
        for pname in ("arm_init.patch", "pe_bootargs.patch", "kern_sysctl.patch"):
            ppath = zba_patch_dir / pname
            subprocess.run(["patch", "-p1", "-N", "--fuzz=0", "-i", str(ppath)], cwd=zba_stage, check=True)

        old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")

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
                elif old_kimi_prefix in tok:
                    tok = tok.replace(old_kimi_prefix, str(kimi))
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

    # 6e. Stage and compile QcomMemorySetup ExtMem KPI + drivers/QcomMemorySetup
    extmem_stager = ksrc / "scripts/stage-qcom-extmem-xnu.py"
    qms_src = ksrc / "drivers/QcomMemorySetup/QcomMemorySetup.cpp"
    xnu_qms_obj = None
    if extmem_stager.exists() and qms_src.exists():
        extmem_stage = relink / "xnu-extmem"
        subprocess.run(["python3", str(extmem_stager), str(tree / ".cache/xnu-work"), str(extmem_stage)], check=True)
        extmem_inc = [f"-I{extmem_stage / 'osfmk'}"]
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
    sched_src = tree / ".cache/xnu-work/osfmk/kern/sched_clutch.c"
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
    cpu_common_src = tree / ".cache/xnu-work/osfmk/arm/cpu_common.c"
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
    sp_src = tree / ".cache/xnu-work/osfmk/kern/sched_prim.c"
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
        sp_c.write_text(sp_txt.replace(sp_hook_target, sp_hook_repl, 1))
        xnu_perf_objs["sched_prim.o"] = compile_xnu_json(
            sp_json,
            sp_c,
            relink / "sched_prim.o",
            [],
        )

    # 6i. Stage and compile XNU osfmk/ipc/mach_msg.c with opt-in audiomxd->launchd rate limiter
    mm_src = tree / ".cache/xnu-work/osfmk/ipc/mach_msg.c"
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
        )
        if mm_txt.count(mm_hook_target) != 1:
            raise SystemExit(f"Unexpected mach_msg.c hook target count: {mm_txt.count(mm_hook_target)}")
        mm_c.write_text(mm_txt.replace(mm_hook_target, mm_hook_repl, 1))
        xnu_perf_objs["mach_msg.o"] = compile_xnu_json(
            mm_json,
            mm_c,
            relink / "mach_msg.o",
            [],
        )

    # 6j. Stage and compile XNU osfmk/kern/thread_call.c with thread_call_invoke callback profiler (heap-backed)
    tc_src = tree / ".cache/xnu-work/osfmk/kern/thread_call.c"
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

        armcpu_tpl = [tok.replace(old_kimi_prefix, str(kimi)) for tok in json.loads(armcpu_cmd_json.read_text())]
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

    flags = shlex.split((xobj / ".LDFLAGS").read_text().strip("\0\n "))
    arch_raw = shlex.split(next(xobj.glob("mach*.link/*.linkarchives")).read_text())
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
    extra_link = [f"-Wl,-force_load,{qud_archive}", str(merge / "cold-oz/ktest_expr.o")]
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
    if args.stk_als:
        pre.extend(["--root", "com.apple.driver.AppleHIDALSService"])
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
