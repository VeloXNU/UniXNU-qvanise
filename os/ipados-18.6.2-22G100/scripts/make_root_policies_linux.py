#!/usr/bin/env python3
"""Linux wrapper matching UniXNU scripts/make-root-policies.py using gcc/clang + OpenSSL 3."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid

UNIXNU_ROOT = Path("../nt01-unixnu/UniXNU")
KIT = UNIXNU_ROOT / "kits/VerifiedRoot"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--window", action="append", required=True, metavar="NAME=IMAGE:VOLUME_UUID")
    parser.add_argument("--generation", type=int, default=1)
    args = parser.parse_args()

    tree = args.tree.resolve()
    host = tree / "build/verified-root-host"
    host.mkdir(parents=True, exist_ok=True)
    keys = host / "keys"
    keys.mkdir(mode=0o700, exist_ok=True)
    os.chmod(keys, 0o700)

    for name in ("owner",):
        private, public = keys / f"{name}.pem", keys / f"{name}-public.pem"
        if not private.exists():
            fd = os.open(private, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
            os.close(fd)
            subprocess.run(
                ["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:3072", "-out", str(private)],
                check=True,
                capture_output=True,
            )
        os.chmod(private, 0o600)
        subprocess.run(
            ["openssl", "pkey", "-in", str(private), "-pubout", "-out", str(public)],
            check=True,
            capture_output=True,
        )

    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        raise SystemExit("Neither clang nor gcc found")
    lib = host / "verified-root.so"
    subprocess.run(
        [
            cc, "-std=c11", "-O2", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
            "-I", str(KIT / "include"), "-I", "/usr/include",
            str(KIT / "src/verified_root.c"), str(KIT / "tests/openssl_provider.c"),
            "-lcrypto", "-o", str(lib),
        ],
        check=True,
    )

    anchors = set()
    for spec in args.window:
        name, sep, rest = spec.partition("=")
        image_text, sep2, volume = rest.rpartition(":")
        if not sep or not sep2 or not name or "/" in name:
            parser.error(f"--window {spec}: expected NAME=IMAGE:VOLUME_UUID")
        image, volume = Path(image_text).resolve(), str(uuid.UUID(volume)).upper()
        if not image.is_file():
            parser.error(f"{image}: not a regular file")
        work = tree / f"build/verified-root-{name}"
        if work.exists():
            shutil.rmtree(work)
        subprocess.run(
            [
                sys.executable, str(KIT / "tools/manifest.py"),
                "--image", str(image),
                "--private-key", str(keys / "owner.pem"),
                "--public-key", str(keys / "owner-public.pem"),
                "--volume-uuid", volume,
                "--generation", str(args.generation),
                "--output", str(work),
            ],
            check=True,
        )
        report = work / "verification.json"
        subprocess.run(
            [
                sys.executable, str(KIT / "tools/verify_image.py"),
                "--library", str(lib),
                "--manifest", str(work / "manifest.bin"),
                "--trusted-key", str(work / "trusted-key.bin"),
                "--image", str(image),
                "--volume-uuid", volume,
                "--minimum-generation", str(args.generation),
                "--output", str(report),
            ],
            check=True,
        )
        envelope = (work / "manifest.bin").read_bytes()
        record = json.loads(report.read_text())
        if (
            record["volume_uuid"] != volume
            or envelope[56:88].hex() != record["image_sha256"]
            or len(envelope) != 544 + 32 * record["blocks_verified"]
        ):
            raise SystemExit(f"{name}: signed manifest does not describe {image}")
        dest = args.output / name
        dest.mkdir(parents=True, exist_ok=True)
        (dest / "manifest.header.bin").write_bytes(envelope[:544])
        shutil.copyfile(work / "trusted-key.bin", dest / "trusted-key.bin")
        shutil.copyfile(report, dest / "verification.json")
        anchors.add(hashlib.sha256((work / "trusted-key.bin").read_bytes()).hexdigest())
        print(
            f"{name}: {record['blocks_verified']} blocks, image {record['image_sha256']}, "
            f"table {work / 'hashes.bin'} ({name}.vroot)"
        )
    if len(anchors) != 1:
        raise SystemExit("the windows were not signed by one owner key")


if __name__ == "__main__":
    main()
