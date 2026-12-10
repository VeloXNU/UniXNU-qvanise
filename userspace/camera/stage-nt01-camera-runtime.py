#!/usr/bin/env python3
"""Build signed arm64e libNt01Cam.dylib, patch & re-sign stock cameracaptured, and stage into gpuaddon + trustcache."""
import argparse
import hashlib
import json
import os
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def verified_codesign_info(path: Path) -> dict:
    subprocess.run(["codesign", "--verify", "--strict", str(path)], check=True)
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        check=True,
        capture_output=True,
        text=True,
    )
    cd = re.search(r"^CDHash=([0-9a-f]{40})$", res.stderr, re.M)
    ident = re.search(r"^Identifier=(.+)$", res.stderr, re.M)
    if not cd or not ident:
        raise RuntimeError(f"Missing codesign info on {path}")
    return {"cdhash": cd.group(1), "identifier": ident.group(1)}


def read_entitlements(path: Path) -> dict:
    res = subprocess.run(
        ["codesign", "--display", "--entitlements", ":-", str(path)],
        check=True,
        capture_output=True,
    )
    return plistlib.loads(res.stdout)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--worktree", type=Path, required=True)
    ap.add_argument("--core", type=Path, required=True)
    ap.add_argument("--os-image", type=Path, required=False)
    ap.add_argument("--patched-cam", type=Path, required=False,
                    help="Reuse an already-patched & signed cameracaptured binary instead of mounting --os-image")
    ap.add_argument("--addon", type=Path, required=True)
    ap.add_argument("--trust", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    if not args.patched_cam and not args.os_image:
        ap.error("either --os-image or --patched-cam is required")

    worktree = args.worktree.resolve()
    cam_dir = worktree / "src/userspace/camera"
    pkg_dir = worktree / "src/kernel/package"
    scripts = args.core.resolve() / "scripts"
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    sdk = subprocess.check_output(
        ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True
    ).strip()

    with tempfile.TemporaryDirectory(dir=out) as tmpdir:
        tmp = Path(tmpdir)
        lib_dir = tmp / "bluetooth-lib"
        bin_dir = tmp / "bin"
        lib_dir.mkdir(parents=True)
        bin_dir.mkdir(parents=True)

        isp_obj = tmp / "nt01_soft_isp.o"
        bridge_obj = tmp / "nt01_camera_bridge.o"
        lib_path = lib_dir / "libNt01Cm.dylib"

        subprocess.run(
            [
                "xcrun", "--sdk", "iphoneos", "clang",
                "-target", "arm64e-apple-ios27.0",
                "-isysroot", sdk,
                "-O2", "-Wall", "-Wextra",
                "-fPIC", "-I", str(cam_dir), "-I", str(pkg_dir),
                "-c", str(cam_dir / "nt01_soft_isp.c"),
                "-o", str(isp_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                "xcrun", "--sdk", "iphoneos", "clang++",
                "-target", "arm64e-apple-ios27.0",
                "-isysroot", sdk,
                "-std=c++17", "-O2", "-Wall", "-Wextra",
                "-fPIC", "-I", str(cam_dir), "-I", str(pkg_dir),
                "-c", str(cam_dir / "nt01_camera_bridge.mm"),
                "-o", str(bridge_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                "xcrun", "--sdk", "iphoneos", "clang++",
                "-target", "arm64e-apple-ios27.0",
                "-isysroot", sdk,
                "-dynamiclib",
                "-install_name", "/usr/lib/libNt01Cm.dylib",
                "-Wl,-reexport-lobjc",
                "-framework", "AVFoundation",
                "-framework", "CoreFoundation",
                "-framework", "CoreGraphics",
                "-framework", "CoreMedia",
                "-framework", "CoreVideo",
                "-framework", "ImageIO",
                "-framework", "IOSurface",
                "-framework", "IOKit",
                "-framework", "Foundation",
                str(isp_obj), str(bridge_obj),
                "-o", str(lib_path),
            ],
            check=True,
        )
        lib_path.chmod(0o755)
        otool_lib = subprocess.check_output(["otool", "-L", str(lib_path)], text=True)
        if "/usr/lib/libobjc.A.dylib" not in otool_lib:
            raise RuntimeError(f"libNt01Cam.dylib missing libobjc reexport:\n{otool_lib}")
        subprocess.run(
            [
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "com.nt01.libNt01Cam",
                str(lib_path),
            ],
            check=True,
        )
        lib_sig = verified_codesign_info(lib_path)

        patched_cam = bin_dir / "cameracaptured"
        if args.patched_cam:
            shutil.copy2(args.patched_cam.resolve(), patched_cam)
            patched_cam.chmod(0o755)
            new_ent = read_entitlements(patched_cam)
            cam_sig = verified_codesign_info(patched_cam)
            otool_cam = subprocess.check_output(["otool", "-L", str(patched_cam)], text=True)
            if "/usr/lib/libNt01Cm.dylib" not in otool_cam:
                raise RuntimeError(f"Reused cameracaptured missing libNt01Cm:\n{otool_cam}")
        else:
            support = runpy.run_path(str(scripts / "build-boot-runtime.py"))
            with support["os_mount"](str(args.os_image.resolve()), tmp) as mounted_os:
                stock_cam = mounted_os / "usr/libexec/cameracaptured"
                if not stock_cam.is_file():
                    raise RuntimeError(f"Missing {stock_cam}")
                raw = stock_cam.read_bytes()
                orig_ent = read_entitlements(stock_cam)
                orig_sig = verified_codesign_info(stock_cam)

            old_dep = b"/usr/lib/libobjc.A.dylib\x00"
            new_dep = b"/usr/lib/libNt01Cm.dylib\x00"
            assert len(old_dep) == len(new_dep) == 25
            cnt = raw.count(old_dep)
            if cnt != 1:
                raise RuntimeError(f"Expected 1 occurrence of {old_dep!r} in cameracaptured, found {cnt}")
            patched = raw.replace(old_dep, new_dep, 1)

            patched_cam.write_bytes(patched)
            patched_cam.chmod(0o755)

            otool_cam = subprocess.check_output(["otool", "-L", str(patched_cam)], text=True)
            if "/usr/lib/libNt01Cm.dylib" not in otool_cam:
                raise RuntimeError(f"Patched cameracaptured missing libNt01Cm:\n{otool_cam}")

            subprocess.run(
                [
                    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                    "--preserve-metadata=identifier,entitlements,flags",
                    str(patched_cam),
                ],
                check=True,
            )
            new_ent = read_entitlements(patched_cam)
            cam_sig = verified_codesign_info(patched_cam)
            if new_ent != orig_ent or cam_sig["identifier"] != orig_sig["identifier"]:
                raise RuntimeError("Patched cameracaptured entitlements or identifier drifted!")

        addon_out = out / "kernel.macho.gpuaddon"
        trust_out = out / "kernel.macho.trustcache"
        if addon_out.exists():
            addon_out.unlink()
        if trust_out.exists():
            trust_out.unlink()

        subprocess.run(
            [
                sys.executable, str(scripts / "addon-add-dir.py"),
                str(args.addon.resolve()), str(addon_out),
                "bluetooth-lib", str(lib_dir),
                "nt01-wifi/bin", str(bin_dir),
            ],
            check=True,
        )
        subprocess.run(
            [
                sys.executable, str(scripts / "trust-append-module.py"),
                str(args.trust.resolve()), str(trust_out),
                lib_sig["cdhash"], cam_sig["cdhash"],
            ],
            check=True,
        )

        # Save unencrypted binaries into out for quick inspection if needed
        shutil.copy2(lib_path, out / "libNt01Cm.dylib")
        shutil.copy2(patched_cam, out / "cameracaptured")

        report = {
            "libNt01Cam": {**lib_sig, "sha256": sha256_bytes(lib_path.read_bytes()), "bytes": lib_path.stat().st_size},
            "cameracaptured": {**cam_sig, "sha256": sha256_bytes(patched_cam.read_bytes()), "bytes": patched_cam.stat().st_size, "entitlements_count": len(new_ent)},
            "addon_sha256": sha256_bytes(addon_out.read_bytes()),
            "trust_sha256": sha256_bytes(trust_out.read_bytes()),
        }
        (out / "camera_runtime_report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
