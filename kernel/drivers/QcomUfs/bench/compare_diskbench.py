#!/usr/bin/env python3
"""Android vs iOS disk speed benchmark runner and comparison report generator."""
from __future__ import annotations

import argparse
import json
import os
import shlex
import subprocess
import sys
from pathlib import Path

MAC_HOST = os.environ.get("VELO_MAC_HOST", "user@mac-build-host")
NDK_CLANG = "/Volumes/data/tools/android-sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang"
ADB = "/Volumes/data/tools/android-sdk/platform-tools/adb"
SERIAL = os.environ.get("VELO_DEVICE_SERIAL", "YOUR_DEVICE_SERIAL")


def parse_diskbench_lines(text: str, os_filter: str | None = None) -> dict[str, dict[str, object]]:
    rows: dict[str, dict[str, object]] = {}
    for raw in text.splitlines():
        idx = raw.find("NT01_DISKBENCH ")
        if idx < 0:
            continue
        fields: dict[str, str] = {}
        for tok in raw[idx + len("NT01_DISKBENCH ") :].strip().split():
            if "=" in tok:
                k, v = tok.split("=", 1)
                fields[k] = v
        os_name = fields.get("os")
        test_name = fields.get("test")
        if not os_name or not test_name:
            continue
        if os_filter and os_name != os_filter:
            continue
        rows[test_name] = {
            "os": os_name,
            "test": test_name,
            "files": int(fields.get("files", "0")),
            "bytes": int(fields.get("bytes", "0")),
            "chunk": int(fields.get("chunk", "0")),
            "ms": int(fields.get("ms", "0")),
            "mbps": float(fields.get("mbps", "0")),
            "iops": int(fields.get("iops", "0")),
            "avg_us": int(fields.get("avg_us", "0")),
            "mode": fields.get("mode", ""),
            "err": int(fields.get("err", "0")),
        }
    return rows


def run_android_via_mac(bench_dir: Path, serial: str) -> dict[str, dict[str, object]]:
    remote_dir = "/tmp/nt01_diskbench_build"
    subprocess.run(["ssh", "-o", "BatchMode=yes", MAC_HOST, f"mkdir -p {shlex.quote(remote_dir)}"], check=True)
    subprocess.run(
        [
            "scp",
            "-q",
            str(bench_dir / "diskbench_spec.h"),
            str(bench_dir / "android_diskbench.c"),
            f"{MAC_HOST}:{remote_dir}/",
        ],
        check=True,
    )
    remote_cmd = (
        f"{shlex.quote(NDK_CLANG)} -O2 -Wall -Wextra "
        f"{shlex.quote(remote_dir + '/android_diskbench.c')} -o {shlex.quote(remote_dir + '/android_diskbench')} && "
        f"{shlex.quote(ADB)} -s {shlex.quote(serial)} push -p {shlex.quote(remote_dir + '/android_diskbench')} /data/local/tmp/nt01_diskbench_bin >/dev/null && "
        f"{shlex.quote(ADB)} -s {shlex.quote(serial)} shell 'chmod 755 /data/local/tmp/nt01_diskbench_bin && /data/local/tmp/nt01_diskbench_bin; rc=$?; rm -f /data/local/tmp/nt01_diskbench_bin; exit $rc' && "
        f"rm -rf {shlex.quote(remote_dir)}"
    )
    proc = subprocess.run(["ssh", "-o", "BatchMode=yes", MAC_HOST, remote_cmd], text=True, capture_output=True)
    if proc.stdout:
        print(proc.stdout.strip())
    if proc.stderr:
        print(proc.stderr.strip(), file=sys.stderr)
    proc.check_returncode()
    return parse_diskbench_lines(proc.stdout, os_filter="android")


def format_comparison(android: dict[str, dict[str, object]], ios: dict[str, dict[str, object]]) -> str:
    order = [
        ("write_small", "Write Small (500 x 4 KiB)"),
        ("write_small_sync", "Write Small fsync (100 x 4 KiB)"),
        ("write_large", "Write Large (64 MiB @ 128 KiB)"),
        ("read_small", "Read Small Data (500 x 4 KiB)"),
        ("read_large", "Read Large Data (64 MiB @ 128 KiB)"),
    ]
    extra_order = [
        ("read_small_sys", "Read Small Verified-Root (500 x 4 KiB)", "read_small"),
        ("read_large_sys", "Read Large Verified-Root (64 MiB @ 128 KiB)", "read_large"),
        ("raw_read_small", "Raw UFS Read Small (500 x 4 KiB)", "read_small"),
        ("raw_read_large", "Raw UFS Read Large (64 MiB @ 128 KiB)", "read_large"),
        ("raw_read_1m", "Raw UFS Read 1 MiB (64 MiB @ 1 MiB)", "read_large"),
    ]
    lines = [
        "| Workload | Android MB/s (IOPS, avg us) | iOS MB/s (IOPS, avg us) | iOS / Android | Notes |",
        "| --- | ---: | ---: | ---: | --- |",
    ]

    def append_row(key: str, label: str, android_fallback: str | None = None) -> None:
        a = android.get(key) or (android.get(android_fallback) if android_fallback else None)
        i = ios.get(key)
        if not a and not i:
            return
        a_str = f"{a['mbps']:.2f} ({a['iops']}, {a['avg_us']}us)" if a else "-"
        i_str = f"{i['mbps']:.2f} ({i['iops']}, {i['avg_us']}us)" if i else "-"
        ratio = f"{(float(i['mbps']) / float(a['mbps']) * 100.0):.1f}%" if (a and i and float(a["mbps"]) > 0) else "-"
        notes = []
        if a:
            notes.append(f"A:{a['mode']}(err={a['err']})")
        if i:
            notes.append(f"i:{i['mode']}(err={i['err']})")
        lines.append(f"| {label} | {a_str} | {i_str} | {ratio} | {', '.join(notes)} |")

    for key, label in order:
        append_row(key, label)

    has_extra = any((k in android or k in ios) for k, _, _ in extra_order)
    if has_extra:
        lines.append("")
        lines.append("### Extra iOS System / Raw UFS Benchmarks (vs Android baseline)")
        lines.append("")
        lines.append("| Workload | Android Ref MB/s (IOPS, avg us) | iOS MB/s (IOPS, avg us) | iOS / Android | Notes |")
        lines.append("| --- | ---: | ---: | ---: | --- |")
        for key, label, fb in extra_order:
            append_row(key, label, fb)

    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run-android", action="store_true", help="Compile and run Android benchmark over adb")
    parser.add_argument("--serial", default=SERIAL, help="Android adb serial")
    parser.add_argument("--android-json", type=Path, help="Read/write Android JSON results")
    parser.add_argument("--ios-log", type=Path, help="Parse iOS NT01_DISKBENCH lines from usb-kernel.log")
    parser.add_argument("--ios-json", type=Path, help="Optional output path for parsed iOS JSON")
    args = parser.parse_args()

    bench_dir = Path(__file__).resolve().parent
    android_rows: dict[str, dict[str, object]] = {}
    if args.run_android:
        android_rows = run_android_via_mac(bench_dir, args.serial)
        if args.android_json:
            args.android_json.parent.mkdir(parents=True, exist_ok=True)
            args.android_json.write_text(json.dumps(android_rows, indent=2) + "\n", encoding="utf-8")
    elif args.android_json and args.android_json.exists():
        android_rows = json.loads(args.android_json.read_text(encoding="utf-8"))

    ios_rows: dict[str, dict[str, object]] = {}
    if args.ios_log:
        ios_rows = parse_diskbench_lines(args.ios_log.read_text(errors="replace"), os_filter="ios")
        if args.ios_json:
            args.ios_json.parent.mkdir(parents=True, exist_ok=True)
            args.ios_json.write_text(json.dumps(ios_rows, indent=2) + "\n", encoding="utf-8")

    if android_rows or ios_rows:
        print()
        print(format_comparison(android_rows, ios_rows))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
