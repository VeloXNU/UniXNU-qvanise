#!/usr/bin/env python3
"""Materialize verified build inputs in a private Mac lane directory."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--dest", required=True, type=Path)
    args = parser.parse_args()
    dest = args.dest.resolve()
    if dest.exists():
        parser.error(f"destination exists: {dest}")
    digest = hashlib.sha256()
    with args.archive.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    if digest.hexdigest() != args.sha256:
        parser.error("build input archive checksum mismatch")
    dest.parent.mkdir(parents=True, exist_ok=True)
    temp = Path(tempfile.mkdtemp(prefix=".kernel-inputs-", dir=dest.parent))
    try:
        env = os.environ.copy()
        env["PATH"] = os.pathsep.join([env.get("PATH", os.defpath), "/opt/homebrew/bin"])
        subprocess.run(["tar", "-xf", str(args.archive.resolve()), "-C", str(temp)], check=True, env=env)
        for rel in (temp / "relocation-files.txt").read_text().splitlines():
            path = (temp / rel).resolve()
            if temp not in path.parents or not path.is_file():
                raise ValueError(f"invalid input record: {rel}")
            data = path.read_bytes()
            if b"@NT01_INPUTS@" not in data:
                raise ValueError(f"missing input path token: {rel}")
            path.write_bytes(data.replace(b"@NT01_INPUTS@", os.fsencode(dest)))
        (temp / "source-archive.sha256").write_text(digest.hexdigest() + "\n")
        temp.rename(dest)
    finally:
        if temp.exists():
            shutil.rmtree(temp)

if __name__ == "__main__":
    main()
