#!/usr/bin/env python3
"""Exercise the existing native supplicant over a simulated WPA2 access point."""
import argparse
import hashlib
from pathlib import Path
import shlex
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--driver", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    root = args.driver.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    original = root / "tests/supplicant_test.c"
    if hashlib.sha256(original.read_bytes()).hexdigest() != "e4b48b4c9fc7812245ad09ad40cf9bbc2c5562f6a147a28e39b13274d57cca8f":
        raise SystemExit("unexpected Ath12kWifi fixture revision")
    source = out / original.name
    shutil.copyfile(original, source)
    subprocess.run(["git", "apply", Path(__file__).resolve().with_name("v7-supplicant-reconnect.patch")],
                   cwd=out, check=True)

    host = root / "out/wpa-host"
    link, = [shlex.split(line) for line in (host / "build.log").read_text().splitlines()
             if " -o wpa_supplicant " in line]
    build = host / "wpa_supplicant"
    replaced = {str(build / "main.o"), str(build / "src/drivers/nw_control_client.o")}
    objects = [item for item in link if item.endswith(".o") and item not in replaced]
    flags = ["-O1", "-g", "-pthread", "-DCONFIG_CTRL_IFACE", "-DCONFIG_DRIVER_SHENG",
             "-DCONFIG_SME", "-DCONFIG_NO_TKIP"]
    for directory in ("out/wpa-src/src", "out/wpa-src/src/utils",
                      "out/wpa-src/wpa_supplicant", "include", "userspace"):
        flags.extend(["-I", str(root / directory)])
    override = out / "client.o"
    subprocess.run([link[0], *flags, "-Dnw_control_client_open=nw_unused_native_open", "-c",
                    root / "userspace/nw_control_client.c", "-o", override], check=True)
    test = out / "supplicant-test"
    subprocess.run([link[0], *flags, source, root / "out/wpa-src/src/crypto/aes-wrap.c",
                    override, *objects, "-o", test], check=True)
    config = out / "test.conf"
    config.write_text("ap_scan=1\n")
    for mode in ("wpa2", "open", "wrong", "scan", "reconnect"):
        subprocess.run([test, config, mode], check=True, timeout=20)


if __name__ == "__main__":
    main()
