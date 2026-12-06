#!/usr/bin/env python3
"""Relink the desktop-common V11 kernel with NT01 Wi-Fi support."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess


def verify(path, expected):
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != expected:
        raise SystemExit(f"{path}: expected {expected}, found {digest}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--v7-build", type=Path, required=True)
    parser.add_argument("--v11-build", type=Path, required=True)
    parser.add_argument("--smp8-build", type=Path, required=True)
    parser.add_argument("--ios-source", type=Path, required=True)
    parser.add_argument("--xnu-source", type=Path, required=True)
    parser.add_argument("--ath12k-headers", type=Path, required=True)
    parser.add_argument("--gpu-merge-build", type=Path, required=True)
    parser.add_argument("--qud-build", type=Path, required=True)
    parser.add_argument("--python", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--live-touch", action="store_true")
    parser.add_argument("--native-wifi-client", action="store_true")
    args = parser.parse_args()
    files = Path(__file__).resolve().parent
    base = args.v7_build.resolve()
    desktop = args.v11_build.resolve()
    smp = args.smp8_build.resolve()
    tree = smp / "stage/out/qvanise/ipados-27.0.1-24A446/qvanise/tree"
    device = args.ios_source.resolve() / "src/kernel"
    package = device / "package"
    xnu_patches = args.xnu_source.resolve() / "patches/nt01-v11-wifi"
    xobj = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    verify(base / "kernel.macho", "10d12990cfba4dc438072b5ff0786cd382a6c04629bd41fd8847b4a25c3a85d8")
    verify(desktop / "kernel.macho", "fa7c1048a3ea85bd05d87f8036f897f438d6c55ef69bf21029dd575a0c7a65a2")
    source = package / "WifiProbe.cpp"
    verify(source, "05491aded77e87785c78e6ad8612bea254e12109f5b608b7a5c859ab229b81cf")
    local_source = out / source.name
    shutil.copyfile(source, local_source)
    subprocess.run(["git", "apply", "--unidiff-zero", files / "nt01-pcie-probe.patch"], cwd=out, check=True)
    src_root = desktop / "gmu-src"
    for subdir in ("integration", "manager"):
        shutil.copytree(src_root / subdir, out / subdir,
                        ignore=shutil.ignore_patterns("*.o", "*.d", "*.log"))
    cmd_db_source = out / "integration/Nt01DisplayCmdDb.cpp"
    verify(cmd_db_source, "1d74a5885b1188aca6a08a200714b3329267a5572a5d31aa017d4d27cdf3da3f")
    verify(out / "manager/Nt01RpmhController.h",
           "a59c3ff8c569e9e712afcb52083e1370f11dc25a5aa76d72b5c43b83ac0a309b")
    subprocess.run(["git", "apply", files / "nt01-wifi-rails.patch"], cwd=out, check=True)
    verify(out / "manager/BcmReadTransport.inc", "10318ea3af4ffff7d3e8201adc11a82df2a05b50616e15d52193d5015c8abe4d")
    subprocess.run(["git", "apply", files / "nt01-wifi-bcm.patch"], cwd=out, check=True)

    compile_db = xobj / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    unit = json.loads(compile_db.read_text().strip().rstrip(","))
    object_path = out / "WifiProbe.o"
    compiled_object = out / "WifiProbe.compiled.o"
    command = []
    items = iter(unit["arguments"])
    for value in items:
        if value == unit["file"]:
            command.append(str(local_source))
        elif value == "-o":
            next(items)
            command.extend(["-o", str(compiled_object)])
        elif value == "-Xclang":
            option = next(items)
            if not option.startswith("-W"):
                command.extend([value, option])
        elif value == "-O2":
            # The v7 fileset has a fixed collection-data address.
            command.append("-Oz")
        elif not value.startswith("-W"):
            command.append(value)
    command.extend(f"-I{path}" for path in (
        tree / ".cache/xnu-work/osfmk", package, tree / "kits/Sm8550Platform",
        args.ath12k_headers.resolve(), files,
    ))
    with (out / "compile.log").open("w") as log:
        subprocess.run(command, cwd=unit["directory"], check=True, stdout=log, stderr=log)
        # The v9 collection has limited space in __PRELINK_TEXT. Keep this
        # object's diagnostics in the kernel's read-only data segment.
        subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64e",
                        "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__wifi_str",
                        "-o", object_path, compiled_object], check=True, stdout=log, stderr=log)

    # This path identifies the entry to replace in the donor link inputs.
    donor_display = tree / "build/native-legacy-display/libNativeLegacyDisplay.late.a"
    touch_archive = desktop / "relink/libNativeLegacyDisplay.late.a"
    verify(touch_archive, "608a1ef21d49aa4249050cc9b23a2cdcecc113e8e3d826e0d8437ae11e868cb5")
    archive = out / touch_archive.name
    shutil.copyfile(touch_archive, archive)
    env = dict(os.environ, ZERO_AR_DATE="1", RC_ProjectSourceVersion="12377.121.6")
    subprocess.run(["xcrun", "ar", "-r", archive, object_path], env=env, check=True)
    if args.native_wifi_client:
        wifi_net = package / "WifiNet.cpp"
        verify(wifi_net, "ed1bac6ca4abbf8fbe8ab9b4db9ea60169c91802b4708127bba0fb7eb572f238")
        patched = out / wifi_net.name
        shutil.copyfile(wifi_net, patched)
        subprocess.run(["patch", "-p1", "-f", "-i", files / "nt01-wifi-native-api.patch"], cwd=out, check=True)
        compiled_net = out / "WifiNet.o"
        net_module = out / "WifiNet.module.o"
        net_object = out / "WifiNet.late.o"
        net_command = [str(patched) if item == str(local_source) else
                       str(compiled_net) if item == str(compiled_object) else item for item in command]
        with (out / "wifi-net-compile.log").open("w") as log:
            subprocess.run(net_command, cwd=unit["directory"], check=True, stdout=log, stderr=log)
            subprocess.run(["llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                            "--globalize-symbol=__GLOBAL__sub_I_WifiNet.cpp", compiled_net, net_module],
                           check=True, stdout=log, stderr=log)
            subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64e",
                            "-rename_section", "__TEXT", "__cstring", "__DATA_CONST", "__wifi_str",
                            "-o", net_object, net_module], check=True, stdout=log, stderr=log)
        subprocess.run(["xcrun", "ar", "-r", archive, net_object], env=env, check=True)
    if args.live_touch:
        touch_source = desktop / "src/TouchProbe.cpp"
        verify(touch_source, "f93013abde7478b9d8bf6ab825e7150d9d7051218ba24800178196ee690ea3e8")
        touch_code = touch_source.read_text()
        touch_hooks = {
            'static void nt01AutoSwipeThread(void *, wait_result_t)': '#include "Nt01UsbTouch.inc"\n\nstatic void nt01AutoSwipeThread(void *, wait_result_t)',
            'extern "C" void native_touch_probe(void) {': 'extern "C" void native_touch_probe(void) {\n    nt01LiveTouchStart();',
            '__ATOMIC_ACQUIRE) != nullptr ? 1 : 0);\n        return;': '__ATOMIC_ACQUIRE) != nullptr ? 1 : 0);\n        nt01LiveTouchAutoSwipeFinished();\n        return;',
            '              native_touch_hid_reports, native_legacy_transfer_calls);\n        return;': '              native_touch_hid_reports, native_legacy_transfer_calls);\n        nt01LiveTouchAutoSwipeFinished();\n        return;',
            '          native_touch_hid_reports, native_legacy_transfer_calls);\n}': '          native_touch_hid_reports, native_legacy_transfer_calls);\n    nt01LiveTouchAutoSwipeFinished();\n}',
            '            thread_deallocate(sthread);': '            thread_deallocate(sthread);\n        else\n            nt01LiveTouchAutoSwipeFinished();',
        }
        for original_hook, updated_hook in touch_hooks.items():
            if touch_code.count(original_hook) != 1:
                raise SystemExit(f"unexpected V11 touch source near {original_hook!r}")
            touch_code = touch_code.replace(original_hook, updated_hook)
        touch_local = out / touch_source.name
        touch_local.write_text(touch_code)
        touch_object = out / "TouchProbe.o"
        command = json.loads((tree / "build/sheng-source-drivers/TouchProbe.command.json").read_text())
        command[command.index("-xc++") + 1] = str(touch_local)
        command[command.index("-o") + 1] = str(touch_object)
        command[command.index("-MF") + 1] = str(out / "TouchProbe.d")
        command = ["-Oz" if arg == "-O2" else arg.replace(f"{smp / 'stage/device'}/", f"{device}/")
                   for arg in command]
        command.extend(["-Wno-error=incompatible-sysroot", "-I", str(touch_source.parent),
                        "-I", str(package), "-I", str(files)])
        with (out / "touch-compile.log").open("w") as log:
            subprocess.run(command, cwd=unit["directory"], check=True, stdout=log, stderr=log)
        subprocess.run(["xcrun", "ar", "-r", archive, touch_object], env=env, check=True)

    command = json.loads((tree / "build/sheng-source-storage/NativeUfs.command.json").read_text())
    cmd_db_object = out / "Nt01DisplayCmdDb.o"
    command[command.index("-xc++") + 1] = str(cmd_db_source)
    command[command.index("-o") + 1] = str(cmd_db_object)
    command[command.index("-MF") + 1] = str(out / "Nt01DisplayCmdDb.d")
    command[command.index("-O2")] = "-Oz"
    command.extend(["-Wno-error=incompatible-sysroot", "-I", str(files)])
    with (out / "rpmh-compile.log").open("w") as log:
        subprocess.run(command, cwd=unit["directory"], check=True, stdout=log, stderr=log)
    original_gmu = desktop / "relink/desktop-gmu.a"
    verify(original_gmu, "9965c90f4056eb74500df9d74f69b2f8b35bb00287dd834c219f573f61aa5b50")
    gmu = out / original_gmu.name
    shutil.copyfile(original_gmu, gmu)
    subprocess.run(["xcrun", "ar", "-r", gmu, cmd_db_object], env=env, check=True)

    flags = shlex.split((xobj / ".LDFLAGS").read_text().strip("\0\n "))
    archives = shlex.split(next(xobj.glob("mach*.link/*.linkarchives")).read_text())
    adreno = desktop / "relink/libAdreno740.a"
    verify(adreno, "6e8013d5bc7667e9488fa141d0c4c4bdebe0af9ff066df8b7f4b040d8e935327")
    donor_gmu = smp / "clock/libNt01SdeResourceProbe.a"
    if not any(str(donor_gmu) in item for item in archives):
        # A stock XNU build omits the V11 desktop lane's GMU archive.
        archives.append(f"-Wl,-force_load,{donor_gmu}")
    replacements = {
        donor_gmu: gmu,
        tree / "build/adreno740/libAdreno740.a": adreno,
        donor_display: archive,
    }
    for old, new in replacements.items():
        updated = [item.replace(str(old), str(new)) for item in archives]
        if updated == archives:
            raise SystemExit(f"missing link input {old}")
        archives = updated
    qud = args.qud_build.resolve()
    source = tree / ".cache/xnu-work/bsd/kern/kern_exec.c"
    verify(source, "1f7d6de4315861dacd7089e3a7d8c819cf856f178b98c339258998cdf4c90e13")
    original_exec = Path("xnu-objs/bsd__kern__kern_exec.o")
    for build in (base, qud):
        verify(build / original_exec, "07d8517c0b45c6805a3d426de9d691dfd3c832bb17823f49751d1dc89330bee7")
    exec_source = out / source.name
    shutil.copyfile(source, exec_source)
    subprocess.run(["patch", "-p1", "-f", "-i", xnu_patches / "kern_exec.patch"], cwd=out, check=True)
    verify(exec_source, "ab79749d22eed76a323104a086f4545f8da7520337b991208b9beea77731cfed")
    exec_object = out / "kern_exec.o"
    exec_entry = json.loads((xobj / "bsd/DEVELOPMENT/kern_exec.o.json").read_text().strip().rstrip(","))
    exec_command = list(exec_entry["arguments"])
    exec_command[exec_command.index(exec_entry["file"])] = str(exec_source)
    exec_command[exec_command.index("-o") + 1] = str(exec_object)
    exec_command = ["-Oz" if arg == "-O2" else arg for arg in exec_command]
    exec_command.extend(["-I", str(files), "-I", str(tree / ".cache/xnu-work/bsd/kern")])
    with (out / "exec-compile.log").open("w") as log:
        subprocess.run(exec_command, cwd=exec_entry["directory"], check=True, stdout=log, stderr=log)
    desktop_filelist = desktop / "relink/qud.filelist"
    verify(desktop_filelist, "46a7517f891b1ab8a2d0457623e2c5be241c20db68a44ce0b7c12ebb33982ce0")
    filelist_lines = desktop_filelist.read_text().splitlines()
    exec_v7 = str(base / original_exec)
    if filelist_lines.count(exec_v7) != 1:
        raise SystemExit("missing v7 kern_exec.o")
    filelist_lines[filelist_lines.index(exec_v7)] = str(exec_object)
    if args.native_wifi_client:
        iokit_object = xobj / "iokit/DEVELOPMENT/IOUserClient.cpo"
        iokit_entry = json.loads(iokit_object.with_suffix(".cpo.json").read_text().strip().rstrip(","))
        iokit_source = Path(iokit_entry["file"])
        verify(iokit_source, "9f29c7f0d6c181c220d0f89be6c85e439899059071d7bc62cc817775d174ea94")
        patched = out / iokit_source.name
        shutil.copyfile(iokit_source, patched)
        subprocess.run(["patch", "-p1", "-f", "-i", xnu_patches / "IOUserClient.patch"], cwd=out, check=True)
        rebuilt = out / iokit_object.name
        iokit_command = list(iokit_entry["arguments"])
        iokit_command[iokit_command.index(str(iokit_source))] = str(patched)
        iokit_command[iokit_command.index("-o") + 1] = str(rebuilt)
        iokit_command.extend(["-I", str(iokit_source.parent)])
        with (out / "wifi-preopen-compile.log").open("w") as log:
            subprocess.run(iokit_command, cwd=iokit_entry["directory"], check=True, stdout=log, stderr=log)
        if filelist_lines.count(str(iokit_object)) != 1:
            raise SystemExit("missing original IOUserClient.cpo")
        filelist_lines[filelist_lines.index(str(iokit_object))] = str(rebuilt)
    filelist = out / "kernel.filelist"
    filelist.write_text("\n".join(filelist_lines) + "\n")

    qud_archive = base / ".cache/qud-out/libQcomXnuUsbDebug.a"
    if args.live_touch:
        verify(qud_archive, "77c9854235a28ae15c1af39481997299b857aa781d48ecf6473a7c879f8d3abe")
        usb = out / "usb-control"
        usb.mkdir()
        usb_source = qud / "qud/kernel/QcomXnuUsbDebug.c"
        usb_control = usb_source.with_name("QcomUsbControl.h")
        verify(usb_source, "22ebcc51536b7d78586785f5c6bcae047de3e5511a4c6c45480bb05525d3c959")
        verify(usb_control, "622c9eda7f4c2a1d30e3512067fbaf5ef70389aae43de162c984a706685f7534")
        for original_path in (usb_source, usb_control):
            shutil.copyfile(original_path, usb / original_path.name)
        subprocess.run(["patch", "-p1", "-f", "-i", files / "nt01-qud-touch.patch"], cwd=usb, check=True)
        record = json.loads((base / ".cache/qud-out/build-report.json").read_text())
        usb_command = list(next(row for row in record["commands"] if str(usb_source) in row))
        usb_command[usb_command.index("-O2")] = "-Oz"
        usb_command[usb_command.index(str(usb_source))] = str(usb / usb_source.name)
        usb_object = usb / "QcomXnuUsbDebug.o"
        usb_command[usb_command.index("-o") + 1] = str(usb_object)
        usb_command.extend(["-I", str(usb_source.parent), "-I", str(files)])
        with (out / "usb-touch-compile.log").open("w") as log:
            subprocess.run(usb_command, cwd=xobj / "pexpert/DEVELOPMENT", stdout=log, stderr=log, check=True)
        archive_copy = usb / qud_archive.name
        shutil.copyfile(qud_archive, archive_copy)
        subprocess.run(["xcrun", "ar", "-r", archive_copy, usb_object], env=env, check=True)
        qud_archive = archive_copy

    native = out / "kernel.unstripped"
    command = flags[:-1] + [
        "-filelist", str(filelist), "lastkerneldataconst.o",
        "lastkernelconstructor.o", "nonlto.o", "version.o", "-o", str(native), flags[-1],
        *archives, f"-Wl,-force_load,{qud_archive}",
        str(args.gpu_merge_build.resolve() / "cold-oz/ktest_expr.o"),
    ]
    with (out / "link.log").open("w") as log:
        subprocess.run(command, cwd=xobj, env=env, stdout=log, stderr=log, check=True)

    prelink_line = next(line[2:] for line in (smp / "build-smp8-benchmark-v2.log").read_text().splitlines()
                        if line.startswith("+ ") and "emit_prelink.py" in line)
    command = shlex.split(prelink_line)
    command[0] = str(args.python.resolve())
    command[command.index("--kernel") + 1] = str(native)
    command[command.index("--output") + 1] = str(out / "kernel.macho")
    with (out / "prelink.log").open("w") as log:
        subprocess.run(command, cwd=tree, stdout=log, stderr=log, check=True)


if __name__ == "__main__":
    main()
