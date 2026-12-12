#!/usr/bin/env python3
"""Fetch iPadOS 18.6.2 (22G100) metadata and small boot components via HTTP Range requests."""
import hashlib
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

UNIXNU_SCRIPTS = Path("../nt01-unixnu/UniXNU/scripts")
sys.path.insert(0, str(UNIXNU_SCRIPTS))
from unixnu.ipsw import RangeFile, im4p_payload  # noqa: E402

IPSW_URL = (
    "https://updates.cdn-apple.com/2025SummerFCS/fullrestores/"
    "093-20862/BF8D92CD-F191-40D3-B49E-7D875A47CE30/"
    "iPad_Pro_M4_18.6.2_22G100_Restore.ipsw"
)
OUT_DIR = Path("./ipsw/22G100")

REQ_ROOTS = [
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.driver.AppleARMPlatform",
    "com.apple.driver.AppleARMWatchdogTimer",
    "com.apple.driver.AppleAudioClockLibs",
    "com.apple.driver.AppleEffaceableStorage",
    "com.apple.driver.AppleIISController",
    "com.apple.driver.AppleM2ScalerCSCDriver",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.driver.ApplePMGR",
    "com.apple.driver.IODARTFamily",
    "com.apple.filesystems.apfs",
    "com.apple.iokit.CoreAnalyticsFamily",
    "com.apple.iokit.IOAVFamily",
    "com.apple.iokit.IOAudio2Family",
    "com.apple.iokit.IOCECFamily",
    "com.apple.iokit.IOCryptoAcceleratorFamily",
    "com.apple.iokit.IOGPUFamily",
    "com.apple.iokit.IOHDCPFamily",
    "com.apple.iokit.IOMobileGraphicsFamily",
    "com.apple.iokit.IOReportFamily",
    "com.apple.iokit.IOSlowAdaptiveClockingFamily",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.iokit.IOSurface",
    "com.apple.kec.Libm",
    "com.apple.kec.corecrypto",
    "com.apple.kext.AppleMatch",
    "com.apple.kext.CoreTrust",
    "com.apple.security.AppleImage4",
    "com.apple.security.sandbox",
    "com.apple.iokit.IOHIDFamily",
    "com.apple.iokit.IOHIDEventDriver",
]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_fileset(macho: bytes) -> list[dict]:
    assert macho[:4] == b"\xcf\xfa\xed\xfe", f"bad magic {macho[:4]!r}"
    ncmds = struct.unpack_from("<I", macho, 16)[0]
    off = 32
    entries = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", macho, off)
        if cmd == 0x80000035:  # LC_FILESET_ENTRY
            vmaddr, foff, str_off, _res = struct.unpack_from("<QQII", macho, off + 8)
            end = macho.index(b"\x00", off + str_off)
            bid = macho[off + str_off:end].decode("utf-8", "replace")
            entries.append({"id": bid, "vmaddr": hex(vmaddr), "fileoff": foff})
        off += cmdsize
    return entries


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    rf = RangeFile(IPSW_URL)
    zf = zipfile.ZipFile(rf)

    bm_bytes = zf.read("BuildManifest.plist")
    (OUT_DIR / "BuildManifest.plist").write_bytes(bm_bytes)
    bm = plistlib.loads(bm_bytes)

    identity = None
    for item in bm["BuildIdentities"]:
        info = item.get("Info", {})
        if info.get("RestoreBehavior") == "Erase" and "iPad16,3" in bm.get("SupportedProductTypes", []):
            dc = info.get("DeviceClass", "")
            # Prefer iPad16,3 device class (j717ap or first matching Erase identity)
            if dc in ("j717ap", "j717bap"):
                identity = item
                break
    if identity is None:
        for item in bm["BuildIdentities"]:
            if item.get("Info", {}).get("RestoreBehavior") == "Erase":
                identity = item
                break
    assert identity is not None, "No Erase BuildIdentity found"

    manifest = identity["Manifest"]
    components = {}
    for comp in ("KernelCache", "DeviceTree", "StaticTrustCache", "Cryptex1,SystemTrustCache"):
        member_path = manifest[comp]["Info"]["Path"]
        raw = zf.read(member_path)
        fname = Path(member_path).name
        out_p = OUT_DIR / fname
        out_p.write_bytes(raw)
        try:
            payload = im4p_payload(raw)
            pay_sha = sha256_bytes(payload)
        except Exception:
            payload = raw
            pay_sha = sha256_bytes(raw)
        components[comp] = {
            "member": member_path,
            "file": fname,
            "size": len(raw),
            "sha256": sha256_bytes(raw),
            "im4p_payload_size": len(payload),
            "im4p_payload_sha256": pay_sha,
        }
        if comp in ("StaticTrustCache", "Cryptex1,SystemTrustCache"):
            tc_p = OUT_DIR / (comp.replace(",", "_") + ".bin")
            tc_p.write_bytes(payload)

    # Record OS and Cryptex1,SystemOS metadata without downloading them
    dmg_meta = {}
    for comp in ("OS", "Cryptex1,SystemOS"):
        if comp in manifest:
            mpath = manifest[comp]["Info"]["Path"]
            zi = zf.getinfo(mpath)
            dmg_meta[comp] = {
                "member": mpath,
                "file": Path(mpath).name,
                "zip_size": zi.file_size,
                "zip_compress_size": zi.compress_size,
                "info": {k: str(v) if not isinstance(v, (str, int, bool, bytes)) else v.hex() if isinstance(v, bytes) else v
                         for k, v in manifest[comp].get("Info", {}).items()},
                "digest_hex": manifest[comp].get("Digest", b"").hex() if isinstance(manifest[comp].get("Digest"), bytes) else str(manifest[comp].get("Digest", "")),
            }

    # Decompress KernelCache
    kc_raw = (OUT_DIR / components["KernelCache"]["file"]).read_bytes()
    kc_payload = im4p_payload(kc_raw)
    lzfse_in = OUT_DIR / "kernelcache.lzfse"
    fat_out = OUT_DIR / "kernelcache.fat"
    decomp_out = OUT_DIR / "kernelcache.decompressed"
    lzfse_in.write_bytes(kc_payload)

    lzfse_bin = shutil.which("lzfse") or ("/opt/unixnu-linux/bin/lzfse" if Path("/opt/unixnu-linux/bin/lzfse").exists() else None)
    if lzfse_bin:
        subprocess.run([lzfse_bin, "-decode", "-i", str(lzfse_in), "-o", str(fat_out)], check=True)
    else:
        # Decode via Mac compression_tool over SSH
        subprocess.run(["scp", "-q", str(lzfse_in), "user@mac-build-host:/tmp/kc18.lzfse"], check=True)
        subprocess.run(["ssh", "user@mac-build-host", "/usr/bin/compression_tool -decode -a lzfse -i /tmp/kc18.lzfse -o /tmp/kc18.fat"], check=True)
        subprocess.run(["scp", "-q", "user@mac-build-host:/tmp/kc18.fat", str(fat_out)], check=True)
        subprocess.run(["ssh", "user@mac-build-host", "rm -f /tmp/kc18.lzfse /tmp/kc18.fat"], check=True)

    fat = fat_out.read_bytes()
    if fat[:4] == b"\xca\xfe\xba\xbe":
        cnt = struct.unpack(">I", fat[4:8])[0]
        slices = [struct.unpack(">5I", fat[8 + 20 * i:28 + 20 * i]) for i in range(cnt)]
        arm64 = [s for s in slices if s[0] == 0x0100000c]
        assert len(arm64) == 1, f"Expected 1 arm64 slice, got {len(arm64)}"
        _, _, off, sz, _ = arm64[0]
        fat = fat[off:off + sz]
    lzfse_in.unlink(missing_ok=True)
    fat_out.unlink(missing_ok=True)
    assert fat[:4] == b"\xcf\xfa\xed\xfe", f"Decompressed kernelcache not 64-bit Mach-O: {fat[:4]!r}"
    decomp_out.write_bytes(fat)

    entries = parse_fileset(fat)
    entry_ids = {e["id"] for e in entries}
    missing_roots = [r for r in REQ_ROOTS if r not in entry_ids]

    # Extract Darwin Kernel Version banner
    darwin_str = ""
    idx = fat.find(b"Darwin Kernel Version ")
    if idx != -1:
        end = fat.find(b"\x00", idx)
        darwin_str = fat[idx:end].decode("utf-8", "replace")

    # Save fileset list
    (OUT_DIR / "fileset_entries.json").write_text(json.dumps(entries, indent=2) + "\n")

    summary = {
        "ipsw_url": IPSW_URL,
        "product_version": bm.get("ProductVersion"),
        "product_build": bm.get("ProductBuildVersion"),
        "supported_products": bm.get("SupportedProductTypes"),
        "all_identities_summary": [
            {
                "DeviceClass": it.get("Info", {}).get("DeviceClass"),
                "RestoreBehavior": it.get("Info", {}).get("RestoreBehavior"),
                "ApChipID": it.get("ApChipID"),
                "ApBoardID": it.get("ApBoardID"),
            }
            for it in bm["BuildIdentities"]
        ],
        "selected_identity": {
            "DeviceClass": identity["Info"]["DeviceClass"],
            "RestoreBehavior": identity["Info"]["RestoreBehavior"],
            "ApChipID": identity["ApChipID"],
            "ApBoardID": identity["ApBoardID"],
            "chip_id_int": int(identity["ApChipID"], 16),
            "board_id_int": int(identity["ApBoardID"], 16),
        },
        "components": components,
        "dmg_metadata": dmg_meta,
        "kernelcache_decompressed_size": len(fat),
        "kernelcache_decompressed_sha256": sha256_bytes(fat),
        "darwin_kernel_version": darwin_str,
        "fileset_entry_count": len(entries),
        "missing_required_roots": missing_roots,
    }
    (OUT_DIR / "manifest_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
