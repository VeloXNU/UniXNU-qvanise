#!/usr/bin/env python3
"""Audit UniXNU and NT01 XNU-12377 patch compatibility against xnu-11417.140.69."""
import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

XNU_DIR = Path("./src/xnu-11417.140.69")
UNIXNU_DIR = Path("../nt01-unixnu/UniXNU")
NT01_PATCH_DIR = Path("../nt01-kit/src/kernel/patches/xnu-12377")
SM8550_PATCH_DIR = UNIXNU_DIR / "out/feeds/UniXNU-sm8550-common-d37b04b3/patches/xnu-12377"
REPORT_PATH = Path("./reports/patch-audit.json")


def load_series(series_file: Path, base_map=None) -> list[Path]:
    out = []
    for raw in series_file.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if ":" in line and base_map:
            prefix, rel = line.split(":", 1)
            p = (base_map[prefix] / rel).resolve()
        else:
            p = (series_file.parent / line).resolve()
        out.append(p)
    return out


def parse_patch_files(patch_path: Path) -> list[str]:
    files = []
    for line in patch_path.read_text(errors="replace").splitlines():
        if line.startswith("diff --git "):
            m = re.match(r"diff --git a/(\S+) b/(\S+)", line)
            if m:
                files.append(m.group(2))
    return files


def try_apply(repo: Path, patch_path: Path, apply_real: bool = True) -> tuple[bool, str]:
    cmd = ["git", "-C", str(repo), "apply"]
    if not apply_real:
        cmd.append("--check")
    cmd.append(str(patch_path))
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode == 0:
        return True, ""
    return False, (res.stderr or res.stdout).strip()


def try_apply_c1(repo: Path, patch_path: Path, apply_real: bool = True) -> tuple[bool, str]:
    cmd = ["git", "-C", str(repo), "apply", "-C1"]
    if not apply_real:
        cmd.append("--check")
    cmd.append(str(patch_path))
    res = subprocess.run(cmd, capture_output=True, text=True)
    return res.returncode == 0, (res.stderr or res.stdout).strip()


def main() -> None:
    core_patches = load_series(UNIXNU_DIR / "profiles/arch/arm64e/patches/xnu/series")
    os_patches = [
        ("zzz-boot-progress.patch", UNIXNU_DIR / "patches/xnu-12377/zzz-boot-progress.patch", "REQUIRED"),
        ("darwin26-syscalls.patch", UNIXNU_DIR / "patches/xnu-12377/darwin26-syscalls.patch", "DROP_NOT_NEEDED"),
        ("darwin26-kpi.patch", UNIXNU_DIR / "patches/xnu-12377/darwin26-kpi.patch", "DROP_NOT_NEEDED"),
        ("darwin26-shared-region.patch", UNIXNU_DIR / "patches/xnu-12377/darwin26-shared-region.patch", "DROP_NOT_NEEDED"),
    ]
    soc_patches = load_series(SM8550_PATCH_DIR / "series")
    board_patches = load_series(NT01_PATCH_DIR / "series")
    extra_nt01 = []
    for sub in ("nt01-boot-perf", "nt01-bootargs", "nt01-perf", "nt01-wifi"):
        extra_nt01.extend(sorted((NT01_PATCH_DIR / sub).glob("*.patch")))

    all_entries = []
    for p in core_patches:
        all_entries.append(("core-arm64e", p, "REQUIRED"))
    for _name, p, policy in os_patches:
        all_entries.append(("os", p, policy))
    for p in soc_patches:
        all_entries.append(("soc-sm8550", p, "REQUIRED"))
    for p in board_patches:
        all_entries.append(("board-nt01", p, "REQUIRED"))
    for p in extra_nt01:
        all_entries.append(("board-nt01-sub", p, "OPTIONAL_SUB"))

    with tempfile.TemporaryDirectory(prefix="xnu11417-audit-") as tmp:
        wt = Path(tmp) / "work"
        subprocess.run(
            ["git", "-C", str(XNU_DIR), "worktree", "add", "--detach", str(wt), "HEAD"],
            check=True, capture_output=True, text=True,
        )
        try:
            results = []
            counts = {}
            for group, ppath, policy in all_entries:
                rel_name = ppath.name if ppath.parent.name == "xnu-12377" else f"{ppath.parent.name}/{ppath.name}"
                if policy == "DROP_NOT_NEEDED":
                    rec = {
                        "group": group,
                        "name": rel_name,
                        "path": str(ppath),
                        "policy": policy,
                        "status": "DROP_NOT_NEEDED",
                        "files": parse_patch_files(ppath),
                    }
                    results.append(rec)
                    counts["DROP_NOT_NEEDED"] = counts.get("DROP_NOT_NEEDED", 0) + 1
                    continue

                ok, err = try_apply(wt, ppath, apply_real=True)
                status = "CLEAN"
                alt_10063 = None
                if not ok:
                    ok_c1, _ = try_apply_c1(wt, ppath, apply_real=False)
                    # Check if xnu-10063 equivalent applies cleanly on wt
                    cand_10063 = UNIXNU_DIR / "patches/xnu" / ppath.name
                    alt_10063_clean = False
                    if cand_10063.is_file():
                        alt_10063_clean, _ = try_apply(wt, cand_10063, apply_real=False)
                        if not alt_10063_clean:
                            alt_10063_clean, _ = try_apply_c1(wt, cand_10063, apply_real=False)
                        alt_10063 = str(cand_10063)
                    status = "CONFLICT_FUZZ_C1_OK" if ok_c1 else ("ALT_10063_OK" if alt_10063_clean else "CONFLICT")
                counts[status] = counts.get(status, 0) + 1
                results.append({
                    "group": group,
                    "name": rel_name,
                    "path": str(ppath),
                    "policy": policy,
                    "status": status,
                    "files": parse_patch_files(ppath),
                    "error": err[:600] if err else "",
                    "alt_10063": alt_10063,
                })
        finally:
            subprocess.run(
                ["git", "-C", str(XNU_DIR), "worktree", "remove", "--force", str(wt)],
                check=False, capture_output=True,
            )

    summary = {"total": len(results), "counts": counts, "patches": results}
    REPORT_PATH.write_text(json.dumps(summary, indent=2) + "\n")
    print("Audit counts:", json.dumps(counts, indent=2))
    print("\nNon-clean patches by group:")
    for r in results:
        if r["status"] not in ("CLEAN", "DROP_NOT_NEEDED"):
            print(f"  [{r['group']}] {r['name']} -> {r['status']} (files: {', '.join(r['files'][:4])})")


if __name__ == "__main__":
    main()
