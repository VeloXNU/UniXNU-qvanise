#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run standalone host C++ ASan/UBSan unit tests for QcomUfs and QcomAppsSmmu."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--output", type=Path, help="Build directory (default temporary dir)")
    args = ap.parse_args()

    tests_dir = Path(__file__).resolve().parent
    qcom_ufs = tests_dir.parent
    qcom_smmu = qcom_ufs.parent / "QcomAppsSmmu"
    core_inc = qcom_ufs / "core"
    plat_inc = qcom_ufs / "platform"
    smmu_inc = qcom_smmu / "include"

    compiler = shutil.which("clang++") or shutil.which("g++")
    if not compiler:
        print("FAIL: neither clang++ nor g++ found on host", file=sys.stderr)
        return 1

    tmp_ctx = tempfile.TemporaryDirectory(prefix="qcom-ufs-tests-") if not args.output else None
    out = Path(tmp_ctx.name) if tmp_ctx else args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    suites = [
        ("SmmuTakeover", qcom_smmu / "tests" / "SmmuTakeover.cpp", [f"-I{smmu_inc}"]),
        ("VerifiedBlockBitmap", tests_dir / "VerifiedBlockBitmap.cpp", [f"-I{core_inc}"]),
        ("ReadAheadCache", tests_dir / "ReadAheadCache.cpp", [f"-I{core_inc}", "-pthread"]),
        ("CompletionWait", tests_dir / "CompletionWait.cpp", [f"-I{core_inc}"]),
        ("TransferPoll", tests_dir / "TransferPoll.cpp", [f"-I{core_inc}"]),
        ("RootCommands", tests_dir / "RootCommands.cpp", [f"-I{core_inc}", f"-I{plat_inc}"]),
        ("RootDiagnostics", tests_dir / "RootDiagnostics.cpp", [f"-I{core_inc}"]),
        ("RootWindowRead", tests_dir / "RootWindowRead.cpp", [f"-I{core_inc}"]),
        ("RootPublication", tests_dir / "RootPublication.cpp", [f"-I{core_inc}"]),
    ]

    try:
        for name, src, extra_inc in suites:
            binary = out / name
            cmd = [
                compiler,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                "-g",
                *extra_inc,
                str(src),
                "-o",
                str(binary),
            ]
            subprocess.run(cmd, check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30)
            print(f"PASS: {name}")

        # Optional RootLayout (requires OpenSSL headers/libcrypto)
        if subprocess.run(["pkg-config", "--exists", "libcrypto"], check=False).returncode == 0 or (
            Path("/usr/include/openssl/sha.h").exists()
        ):
            binary = out / "RootLayout"
            cmd = [
                compiler,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                "-g",
                f"-I{core_inc}",
                str(tests_dir / "RootLayout.cpp"),
                "-lcrypto",
                "-o",
                str(binary),
            ]
            subprocess.run(cmd, check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=30)
            print("PASS: RootLayout")
        else:
            print("SKIP: RootLayout (libcrypto headers not installed)")
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
