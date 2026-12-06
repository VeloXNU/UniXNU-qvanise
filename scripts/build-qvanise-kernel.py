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
        compile_one(cxx_disp, ksrc / "package/AudioProbe.cpp", relink / "AudioProbe.o",
                    disp_inc + ["-DNT01_AUDIO"], opt="-Oz"),
        deferred_driver(audio_svc_obj, "ShengAudioService.cpp"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/AdspProbe.cpp", relink / "AdspProbe.o", disp_inc + ["-DNT01_MANAGED_ADSP"], opt="-Oz")),
        compile_one(c_bsd, nvt_fw_c, relink / "NvtFirmware.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(c_bsd, ksrc / "drivers/ShengNovatekTouch/NvtProtocol.c", relink / "NvtProtocol.o", disp_inc, workdir=c_bsd_cwd, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "drivers/ShengNovatekTouch/Nt01NvtContact.cpp", relink / "Nt01NvtContact.o", disp_inc, opt="-Oz"),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/Nt01TlmmPdc.cpp", relink / "Nt01TlmmPdc.o", disp_inc, opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/TouchProbe.cpp", relink / "TouchProbe.o", disp_inc, opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/BluetoothProbe.cpp", relink / "BluetoothProbe.o",
                    disp_inc + [f"-I{ksrc}/drivers/QcaBluetooth/include", "-DNT01_BLUETOOTH"], opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/ButtonProbe.cpp", relink / "ButtonProbe.o",
                    disp_inc + ["-DNT01_BUTTONS"], opt="-Oz")),
        relocate_cstrings(compile_one(cxx_disp, ksrc / "package/ShengSleep.cpp", relink / "ShengSleep.o",
                    disp_inc + ["-DNT01_SLEEP"], opt="-Oz")),
        compile_one(cxx_disp, ksrc / "package/CpuFreqProbe.cpp", relink / "CpuFreqProbe.o", disp_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "package/HidInputProbe.cpp", relink / "HidInputProbe.o", disp_inc, opt="-Oz"),
        compile_one(cxx_disp, ksrc / "package/LegacyDisplayProbe.cpp", relink / "LegacyDisplayProbe.o", disp_inc + ["-DNT01_WITH_DESKTOP_GMU=1"], opt="-Oz"),
        hid_late,
    ]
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
                     str(probe_raw) if x == "__WIFI_OBJ__" else x for x in wifi_base_cmd]
        subprocess.run(probe_cmd, cwd=unit["directory"], env=env_c, check=True)
        subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64e",
                        "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__wifi_str",
                        "-o", str(probe_obj), str(probe_raw)], check=True)

        net_raw = relink / "WifiNet.raw.o"
        net_mod = relink / "WifiNet.module.o"
        net_late = relink / "WifiNet.late.o"
        net_cmd = [str(ksrc / "package/WifiNet.cpp") if x == "__WIFI_SRC__" else
                   str(net_raw) if x == "__WIFI_OBJ__" else x for x in wifi_base_cmd]
        subprocess.run(net_cmd, cwd=unit["directory"], env=env_c, check=True)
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
    for expected in ("NativeAES.late.o", "BluetoothProbe.o", "QcomGlink.o", "QcomQrtr.o", "ShengQrtr.o"):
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

    # 5. Compile Nt01PmgrProvider.o & KernelConfigTables.o
    pmgr_obj = relocate_cstrings(
        compile_one(cxx_disp, ksrc / "pmgr/Nt01PmgrProvider.cpp", relink / "Nt01PmgrProvider.o", disp_inc, opt="-Oz"),
        "__pmgr_str",
    )
    kcfg_obj = compile_one(cxx_disp, ksrc / "gmu/KernelConfigTables.cpp", relink / "KernelConfigTables.o", disp_inc, opt="-O2")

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
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/superspeed-cdc.patch")],
                       cwd=staging, check=True)
        subprocess.run(["patch", "-p1", "-l", "-i", str(ksrc / "patches/qud/usb-touch-ctl.patch")],
                       cwd=staging, check=True)
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/usb-log-ring.patch")],
                       cwd=staging, check=True)
        tests = staging / "tests"
        tests.mkdir(exist_ok=True)
        shutil.copy2(upstream.parent / "tests/test_dwc3.c", tests)
        subprocess.run(["patch", "-p1", "-i", str(ksrc / "patches/qud/superspeed-cdc-test.patch")],
                       cwd=staging, check=True)
        model = staging / "test_dwc3"
        subprocess.run(["xcrun", "--sdk", "macosx", "clang", "-std=c11", "-I.", "usb/Dwc3.c",
                        "tests/test_dwc3.c", "-o", str(model)], cwd=staging, check=True)
        subprocess.run([str(model)], check=True)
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
            subprocess.run(cmd, cwd=c_bsd_cwd, env=env_c, check=True)
            objects.append(str(obj))
        qud_archive = relink / qud_archive.name
        shutil.copy2(qud_build / qud_archive.name, qud_archive)
        subprocess.run(["ar", "r", str(qud_archive), *objects], env=env_ar, check=True)
        subprocess.run(["ranlib", str(qud_archive)], env=env_ar, check=True)

    # 6. Link mach.development & prelink kernel.macho
    exec_obj = None
    iokit_obj = None
    if args.wifi:
        exec_src_orig = tree / ".cache/xnu-work/bsd/kern/kern_exec.c"
        exec_src = relink / "kern_exec.c"
        shutil.copy2(exec_src_orig, exec_src)
        subprocess.run(["patch", "-p1", "-f", "-i", str(ksrc / "patches/xnu-12377/nt01-wifi/kern_exec.patch")],
                       cwd=relink, check=True)
        exec_entry = json.loads((xobj / "bsd/DEVELOPMENT/kern_exec.o.json").read_text().strip().rstrip(","))
        exec_obj = relink / "kern_exec.o"
        exec_cmd = list(exec_entry["arguments"])
        exec_cmd[exec_cmd.index(exec_entry["file"])] = str(exec_src)
        exec_cmd[exec_cmd.index("-o") + 1] = str(exec_obj)
        exec_cmd = ["-Oz" if a == "-O2" else a for a in exec_cmd]
        exec_cmd.extend(["-I", str(ksrc / "wifi"), "-I", str(tree / ".cache/xnu-work/bsd/kern")])
        subprocess.run(exec_cmd, cwd=exec_entry["directory"], env=env_c, check=True)

        iokit_orig_obj = xobj / "iokit/DEVELOPMENT/IOUserClient.cpo"
        iokit_entry = json.loads(iokit_orig_obj.with_suffix(".cpo.json").read_text().strip().rstrip(","))
        iokit_src_orig = Path(iokit_entry["file"])
        iokit_src = relink / "IOUserClient.cpp"
        shutil.copy2(iokit_src_orig, iokit_src)
        subprocess.run(["patch", "-p1", "-f", "-i", str(ksrc / "patches/xnu-12377/nt01-wifi/IOUserClient.patch")],
                       cwd=relink, check=True)
        iokit_obj = relink / "IOUserClient.cpo"
        iokit_cmd = list(iokit_entry["arguments"])
        iokit_cmd[iokit_cmd.index(str(iokit_src_orig))] = str(iokit_src)
        iokit_cmd[iokit_cmd.index("-o") + 1] = str(iokit_obj)
        iokit_cmd.extend(["-I", str(iokit_src_orig.parent)])
        subprocess.run(iokit_cmd, cwd=iokit_entry["directory"], env=env_c, check=True)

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
            "bsd/sys/ubc_internal.h",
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

        old_kimi_prefix = os.environ.get("VELO_LEGACY_STAGE_PREFIX", "/opt/veloxnu/stage")
        perf_units = [
            ("bsd/kern/ubc_subr.c", xobj / "bsd/DEVELOPMENT/ubc_subr.o.json", True),
            ("bsd/kern/mach_loader.c", xobj / "bsd/DEVELOPMENT/mach_loader.o.json", True),
            ("bsd/kern/kern_memorystatus.c", xobj / "bsd/DEVELOPMENT/kern_memorystatus.o.json", True),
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
        xnu_qms_obj = compile_one(
            cxx_ufs,
            qms_src,
            relink / "QcomMemorySetup.o",
            [f"-I{ksrc / 'drivers/QcomMemorySetup'}", "-Wno-error"],
        )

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
        for x in arch_raw
    ]
    if str(desktop_gmu) not in " ".join(arch):
        arch.append(f"-Wl,-force_load,{desktop_gmu}")
    native = relink / "mach.development.bcm2837.unstripped.noctf"
    cmd = (
        flags[:-1]
        + ["-filelist", str(qlist), "lastkerneldataconst.o", "lastkernelconstructor.o", "nonlto.o", "version.o", "-o", str(native), flags[-1]]
        + arch
        + [f"-Wl,-force_load,{qud_archive}", str(merge / "cold-oz/ktest_expr.o")]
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
