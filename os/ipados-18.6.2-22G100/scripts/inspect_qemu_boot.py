#!/usr/bin/env python3
"""Boot an xnu-11417 kernel in QEMU with monitor, then capture registers, dmesg, and symbols."""
import argparse
import bisect
import re
import shutil
import socket
import struct
import subprocess
import time
from pathlib import Path

UNIXNU_ROOT = Path("../nt01-unixnu/UniXNU")
DIAG_BOOT = Path("../nt01-tools/UniXNU-reference/package/Build/Out/AARCH64-DEBUG/UniXNU.efi")
DARWINBOOT = Path("../nt01-tools/UniXNU-reference/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi")
MAKE_DT = UNIXNU_ROOT / "scripts/qemu-entry/make-dt.py"
AAVMF_CODE = Path("/usr/share/AAVMF/AAVMF_CODE.fd")
AAVMF_VARS = Path("/usr/share/AAVMF/AAVMF_VARS.fd")

MH_MAGIC_64 = 0xFEEDFACF
MH_FILESET = 0xC
LC_SYMTAB = 0x2
LC_FILESET_ENTRY = 0x80000035


def parse_kernel_symbols(macho_path: Path):
    """Parse (addr, name) symbols from MH_EXECUTE or com.apple.kernel inside MH_FILESET."""
    data = macho_path.read_bytes()
    magic, _, _, filetype, ncmds, sizeofcmds, _ = struct.unpack_from("<IIIIIII", data, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f"Unexpected Mach-O magic: {magic:#x}")

    base_off = 0
    top_segs = []
    kext_ranges = []
    pos = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == 0x19:
            vmaddr, vmsize = struct.unpack_from("<QQ", data, pos + 24)
            if vmsize:
                top_segs.append(vmaddr)
        elif filetype == MH_FILESET and cmd == LC_FILESET_ENTRY:
            _vm, hdr, soff = struct.unpack_from("<QQI", data, pos + 8)
            end = data.find(b"\x00", pos + soff, pos + cmdsize)
            entry_id = data[pos + soff:end].decode("ascii", errors="replace")
            incmds = struct.unpack_from("<I", data, hdr + 16)[0]
            ipos = hdr + 32
            for _ in range(incmds):
                icmd, isz = struct.unpack_from("<II", data, ipos)
                if icmd == 0x19:
                    seg = data[ipos + 8:ipos + 24].split(b"\x00")[0].decode("ascii", errors="replace")
                    svm, ssz = struct.unpack_from("<QQ", data, ipos + 24)
                    if ssz and seg in ("__TEXT_EXEC", "__TEXT"):
                        kext_ranges.append((svm, svm + ssz, f"{entry_id}:{seg}"))
                ipos += isz
        pos += cmdsize
    top_base = min(top_segs) if top_segs else 0

    if filetype == MH_FILESET:
        pos = 32
        found = None
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", data, pos)
            if cmd == LC_FILESET_ENTRY:
                _vmaddr, fileoff, stroff = struct.unpack_from("<QQI", data, pos + 8)
                end = data.find(b"\x00", pos + stroff, pos + cmdsize)
                entry_id = data[pos + stroff:end].decode("ascii", errors="replace")
                if entry_id == "com.apple.kernel":
                    found = fileoff
                    break
            pos += cmdsize
        if found is None:
            raise ValueError("com.apple.kernel LC_FILESET_ENTRY not found")
        base_off = found
        magic, _, _, _, ncmds, sizeofcmds, _ = struct.unpack_from("<IIIIIII", data, base_off)
        if magic != MH_MAGIC_64:
            raise ValueError(f"Unexpected inner kernel magic: {magic:#x}")

    symtab = None
    pos = base_off + 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", data, pos + 8)
            symtab = (symoff, nsyms, stroff, strsize)
            break
        pos += cmdsize
    if symtab is None:
        return [], {}, top_base, kext_ranges

    symoff, nsyms, stroff, strsize = symtab
    # Handle fileset-wide offsets vs relative offsets cleanly
    if symoff >= len(data) or stroff + strsize > len(data):
        raise ValueError("LC_SYMTAB out of file bounds")

    syms = []
    by_name = {}
    for i in range(nsyms):
        n_strx, n_type, n_sect, _n_desc, n_value = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
        if (n_type & 0x0E) == 0 or n_value < 0xFFFF000000000000:
            continue
        if (n_type & 0xE0) != 0:  # ignore STAB debug entries
            continue
        end = data.find(b"\x00", stroff + n_strx, stroff + strsize)
        name = data[stroff + n_strx:end].decode("ascii", errors="replace")
        if name:
            syms.append((n_value, name))
            by_name.setdefault(name, n_value)

    syms.sort(key=lambda x: x[0])
    return syms, by_name, top_base, kext_ranges


class QemuMonitor:
    def __init__(self, sock_path: Path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(10.0)
        self.sock.connect(str(sock_path))
        self.buf = b""
        self._read_until_prompt()

    def _read_until_prompt(self) -> str:
        while b"(qemu) " not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                break
            self.buf += chunk
        idx = self.buf.find(b"(qemu) ")
        if idx == -1:
            out = self.buf
            self.buf = b""
        else:
            out = self.buf[:idx]
            self.buf = self.buf[idx + len(b"(qemu) "):]
        return out.decode("utf-8", errors="replace")

    def cmd(self, text: str) -> str:
        self.sock.sendall((text.rstrip("\n") + "\n").encode("ascii"))
        return self._read_until_prompt()

    def read_qwords(self, va: int, count: int):
        out = self.cmd(f"x /{count}gx {va:#x}")
        vals = []
        for line in out.splitlines():
            if ":" not in line:
                continue
            rhs = line.split(":", 1)[1]
            for tok in rhs.split():
                if tok.startswith("0x"):
                    vals.append(int(tok, 16))
        return vals

    def read_bytes(self, va: int, length: int) -> bytes:
        data = bytearray()
        chunk = 256
        for off in range(0, length, chunk):
            n = min(chunk, length - off)
            out = self.cmd(f"x /{n}xb {va + off:#x}")
            for line in out.splitlines():
                if ":" not in line:
                    continue
                rhs = line.split(":", 1)[1]
                for tok in rhs.split():
                    if tok.startswith("0x"):
                        data.append(int(tok, 16))
        return bytes(data)

    def read_cstr(self, va: int, max_len: int = 512) -> str:
        raw = self.read_bytes(va, max_len)
        nul = raw.find(0)
        if nul != -1:
            raw = raw[:nul]
        return raw.decode("utf-8", errors="replace")

    def close(self):
        try:
            self.cmd("quit")
        except Exception:
            pass
        self.sock.close()


def stage_and_run(args):
    out = args.output.resolve()
    esp = out / "esp"
    payloads = esp / "EFI/UniXNU/Payloads"
    payloads.mkdir(parents=True, exist_ok=True)
    (esp / "EFI/BOOT").mkdir(parents=True, exist_ok=True)

    shutil.copyfile(DIAG_BOOT, esp / "EFI/BOOT/BOOTAA64.EFI")
    shutil.copyfile(DARWINBOOT, payloads / "DarwinBoot.efi")
    shutil.copyfile(args.kernel, payloads / "kernel.macho")

    trust_sidecar = payloads / "kernel.macho.trustcache"
    if args.trust_cache:
        shutil.copyfile(args.trust_cache, trust_sidecar)
    else:
        trust_sidecar.unlink(missing_ok=True)

    adt = payloads / "kernel.macho.adt"
    dt_cmd = [
        "python3", str(MAKE_DT),
        "--output", str(adt),
        "--dram-size", str(2048 * 1024 * 1024),
        "--qemu-accel", "tcg",
        "--armvirt",
        "--armcpu",
        "--nvram-proxy",
        "--crypto-hash-method", "sha2-384",
        "--amfi-platform-only",
    ]
    if args.armdt:
        dt_cmd.extend(["--platform-compatible", "xiaomi,sheng"])
    if args.trust_cache:
        dt_cmd.append("--trust-cache")
    subprocess.run(dt_cmd, check=True)

    kargs = (
        f"-v serial=3 debug=0x14e kt_fixed_zones=120 use_contiguous_hint=0 -no_slto_panic "
        f"sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 {args.extra_args}"
    ).strip()
    (esp / "EFI/UniXNU/unixnu.toml").write_text(
        f'''version = 1
[boot]
timeout = 1
default = "ipados18"
[kits]
autoload = false
[[driver]]
path = "Payloads/DarwinBoot.efi"
[[entry]]
id = "ipados18"
title = "iPadOS 18.6.2 (22G100) xnu-11417"
type = "xnu"
path = "Payloads/kernel.macho"
args = "{kargs}"
'''
    )

    vars_fd = out / "vars.fd"
    shutil.copyfile(AAVMF_VARS, vars_fd)
    uart_log = out / "uart.log"
    uart_log.unlink(missing_ok=True)
    sock_path = out / "qemu-mon.sock"
    sock_path.unlink(missing_ok=True)

    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,virtualization=off,secure=off,gic-version=3",
        "-accel", "tcg",
        "-cpu", "cortex-a710",
        "-m", "2048",
        "-smp", "1",
        "-device", "ramfb",
        "-display", "none",
        "-nic", "none",
        "-no-reboot",
        "-serial", f"file:{uart_log}",
        "-monitor", f"unix:{sock_path},server=on,wait=off",
        "-drive", f"if=pflash,format=raw,readonly=on,file={AAVMF_CODE}",
        "-drive", f"if=pflash,format=raw,file={vars_fd}",
        "-drive", f"if=none,id=esp,format=raw,readonly=on,file=fat:{esp}",
        "-device", "virtio-blk-pci,drive=esp",
    ]
    if args.disk:
        cmd.extend([
            "-global", "virtio-mmio.force-legacy=false",
            "-drive", f"if=none,id=disk0,format=raw,readonly=on,file={args.disk.resolve()}",
            "-device", "virtio-blk-device,drive=disk0",
        ])

    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(50):
            if sock_path.exists():
                break
            time.sleep(0.1)
        time.sleep(args.wait)

        if proc.poll() is not None:
            raise RuntimeError(f"QEMU exited early with code {proc.returncode}: {proc.stderr.read()}")

        mon = QemuMonitor(sock_path)
        try:
            mon.cmd("stop")
            mon.cmd(f"screendump {out / 'screen.ppm'}")
            regs = mon.cmd("info registers")

            def grab_reg(pattern):
                m = re.search(pattern, regs)
                return int(m.group(1), 16) if m else None

            pc = grab_reg(r"PC=([0-9a-fA-F]+)")
            sp = grab_reg(r"SP=([0-9a-fA-F]+)")
            x29 = grab_reg(r"X29=([0-9a-fA-F]+)")
            x30 = grab_reg(r"X30=([0-9a-fA-F]+)")
            pstate = grab_reg(r"PSTATE=([0-9a-fA-F]+)")
            ttbr1 = grab_reg(r"TTBR1_EL1=([0-9a-fA-F]+)")
            vbar = grab_reg(r"VBAR_EL1=([0-9a-fA-F]+)")

            syms, by_name, top_base, kext_ranges = parse_kernel_symbols(args.kernel)
            sym_addrs = [s[0] for s in syms]
            min_va = top_base or (sym_addrs[0] if sym_addrs else 0)
            max_va = sym_addrs[-1] if sym_addrs else 0
            kext_max = max((e for _, e, _ in kext_ranges), default=max_va)
            va_hi = max(max_va, kext_max)

            uart_text = uart_log.read_text(errors="replace") if uart_log.exists() else ""
            uart_va_m = re.search(r"\bva=(?:0x)?([0-9a-fA-F]{8,16})\b", uart_text)
            uart_va = int(uart_va_m.group(1), 16) if uart_va_m else None

            evb_static = by_name.get("_ExceptionVectorsBase")
            slide = 0
            slide_src = "default=0"
            if vbar and evb_static:
                slide = vbar - evb_static
                slide_src = "vbar"
            elif uart_va and top_base:
                slide = uart_va - top_base
                slide_src = f"uart_va({uart_va:#x})-top_base({top_base:#x})"
            elif top_base:
                chk = mon.read_qwords(top_base, 1)
                if chk and (chk[0] & 0xFFFFFFFF) == MH_MAGIC_64:
                    slide = 0
                    slide_src = f"macho_magic@{top_base:#x}"

            ref_hi = vbar or (pc if (pc and pc >= 0xFFFF000000000000) else None) or (top_base + slide)
            hi36 = ref_hi & 0xFFFFFFF000000000
            hi39 = ref_hi & 0xFFFFFF8000000000
            hi40 = ref_hi & 0xFFFFFF0000000000

            def normalize_va(va: int) -> int:
                if min_va + slide <= va <= va_hi + slide:
                    return va
                for cand in (
                    (va & 0x0000000FFFFFFFFF) | hi36,
                    (va & 0x0000007FFFFFFFFF) | hi39,
                    (va & 0x000000FFFFFFFFFF) | hi40,
                    (va & 0x0000000FFFFFFFFF) | 0xFFFFFFF000000000,
                    (va & 0x0000007FFFFFFFFF) | 0xFFFFFF8000000000,
                    (va & 0x000000FFFFFFFFFF) | 0xFFFFFF0000000000,
                    (va & 0x0000007FFFFFFFFF) | 0xFFFFFE0000000000,
                ):
                    if min_va + slide <= cand <= va_hi + slide:
                        return cand
                return (va & 0x0000000FFFFFFFFF) | hi36

            def owner_of(static_va: int) -> str:
                owners = [lbl for b, e, lbl in kext_ranges if b <= static_va < e]
                return f" [{owners[0]}]" if owners else ""

            def symbolicate(va: int) -> str:
                nva = normalize_va(va)
                static_va = nva - slide
                owner = owner_of(static_va)
                idx = bisect.bisect_right(sym_addrs, static_va) - 1
                if 0 <= idx < len(syms) and not (owner and "com.apple.kernel" not in owner):
                    s_va, s_name = syms[idx]
                    off = static_va - s_va
                    if off < 0x100000:
                        return f"{nva:#x} ({s_name}+{off:#x}){owner}"
                return f"{nva:#x}{owner}" if owner else f"{va:#x}"

            lines = [
                f"kernel: {args.kernel}",
                f"uart.log bytes: {uart_log.stat().st_size if uart_log.exists() else 0}",
                f"PC       = {symbolicate(pc) if pc is not None else 'None'}",
                f"LR (X30) = {symbolicate(x30) if x30 is not None else 'None'}",
                f"FP (X29) = {x29:#x}" if x29 is not None else "FP = None",
                f"SP       = {sp:#x}" if sp is not None else "SP = None",
                f"PSTATE   = {pstate:#x}" if pstate is not None else "PSTATE = None",
                f"VBAR_EL1 = {vbar:#x}" if vbar is not None else "VBAR_EL1 = None",
                f"TTBR1_EL1= {ttbr1:#x}" if ttbr1 is not None else "TTBR1_EL1 = None",
                f"top_base={top_base:#x}, evb_static={evb_static:#x}, computed_slide={slide:#x} ({slide_src})",
                "",
                "=== Backtrace ===",
            ]

            fp = x29
            for depth in range(16):
                if not fp or fp < 0xFFFF000000000000 or (fp & 0x7):
                    break
                pair = mon.read_qwords(fp, 2)
                if len(pair) < 2:
                    break
                next_fp, lr = pair
                lines.append(f"  #{depth}: {symbolicate(lr)}  (fp={fp:#x})")
                if next_fp == 0 or next_fp <= fp:
                    break
                fp = next_fp

            lines.append("")
            lines.append("=== Globals ===")
            for gname in ("_source_corecrypto14_status", "_armvirt_platform_configured"):
                gva = by_name.get(gname)
                if gva:
                    vals = mon.read_qwords(gva + slide, 1)
                    if vals:
                        v32 = vals[0] & 0xFFFFFFFF
                        lines.append(f"  {gname} (@ {gva + slide:#x}) = {v32:#x}")

            panic_ptr_va = by_name.get("_debugger_panic_str")
            if panic_ptr_va:
                pvals = mon.read_qwords(panic_ptr_va + slide, 1)
                if pvals and pvals[0]:
                    pstr = mon.read_cstr(pvals[0], 512)
                    lines.append(f"  _debugger_panic_str (@ {pvals[0]:#x}) = {pstr!r}")
                else:
                    lines.append(f"  _debugger_panic_str = NULL ({pvals})")

            msgbufp_va = by_name.get("_msgbufp")
            lines.append("")
            lines.append("=== _msgbufp dmesg ===")
            if msgbufp_va:
                mptr = mon.read_qwords(msgbufp_va + slide, 1)
                if mptr and mptr[0]:
                    hdr = mon.read_qwords(mptr[0], 3)
                    if len(hdr) == 3:
                        magic = hdr[0] & 0xFFFFFFFF
                        msize = (hdr[0] >> 32) & 0xFFFFFFFF
                        bufx = hdr[1] & 0xFFFFFFFF
                        bufr = (hdr[1] >> 32) & 0xFFFFFFFF
                        bufc = hdr[2]
                        lines.append(
                            f"  msgbuf @ {mptr[0]:#x}: magic={magic:#x} size={msize} bufx={bufx} bufr={bufr} bufc={bufc:#x}"
                        )
                        if bufc and magic == 0x063061 and 0 < bufx <= 65536:
                            to_read = min(bufx, 32768)
                            raw_msg = mon.read_bytes(bufc, to_read)
                            lines.append(raw_msg.decode("utf-8", errors="replace"))
                        elif bufc and magic == 0x063061:
                            to_read = min(msize, 32768)
                            raw_msg = mon.read_bytes(bufc, to_read)
                            lines.append(raw_msg.decode("utf-8", errors="replace"))
                else:
                    lines.append("  _msgbufp is NULL")

            lines.extend(["", "=== uart.log ===", uart_text.rstrip("\n")])
            report = "\n".join(lines) + "\n"
            (out / "inspect.txt").write_text(report)
            print(report)
        finally:
            mon.close()
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--wait", type=int, default=22)
    p.add_argument("--extra-args", default="")
    p.add_argument("--trust-cache", type=Path)
    p.add_argument("--armdt", action="store_true")
    p.add_argument("--disk", type=Path)
    args = p.parse_args()
    stage_and_run(args)


if __name__ == "__main__":
    main()
