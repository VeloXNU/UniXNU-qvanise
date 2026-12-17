#!/usr/bin/env python3
"""Isolated xnu-11417 fileset-prelink wrapper for iPadOS 18.6.2 (22G100).

xnu-11417 arm_vm_init.c derives segPLKTEXTEXECB from segLASTB + segSizeLAST and
requires segKCTEXTEXECB <= segLASTB (native kernel __TEXT_EXEC/__KLD/__LAST
placed at the front of the __TEXT_EXEC collection root, before retained KEXTs).
"""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

PRELINK_DIR = Path("../nt01-unixnu/UniXNU/kits/XnuPrelink")
if str(PRELINK_DIR) not in sys.path:
    sys.path.insert(0, str(PRELINK_DIR))

import fileset_emit
import fileset_layout
import fileset_match
import fileset_segmented
import emit_prelink
from fileset_layout import align

LOCAL_FIXTURES_DIR = Path("./fixtures")


def install_local_fixtures():
    """Extend XnuPrelink reviewed fixtures/sites with ./fixtures/."""
    orig_sig = fileset_match.matcher_signature
    orig_reviewed_records = fileset_match.Matcher.reviewed_records
    orig_reviewed_sites = fileset_emit.reviewed_sites

    def local_fixture_files():
        if not LOCAL_FIXTURES_DIR.is_dir():
            return []
        return sorted(LOCAL_FIXTURES_DIR.glob("fileset-*-symbols.json"))

    def patched_sig():
        d = hashlib.sha256(orig_sig().encode())
        for path in local_fixture_files():
            d.update(path.name.encode() + b"\0" + path.read_bytes())
        return d.hexdigest()

    def patched_reviewed_records(self, inputs):
        yield from orig_reviewed_records(self, inputs)
        for path in local_fixture_files():
            record = json.loads(path.read_text())
            pinned = record["inputs"]
            if (pinned["kernelcache_sha256"], pinned["entry"]) == (inputs["kernelcache_sha256"], inputs["entry"]):
                yield record

    def patched_reviewed_sites(inputs, native, collection_slide):
        sites = orig_reviewed_sites(inputs, native, collection_slide)
        names = {}
        for address, symbols in native.symbols().items():
            for name in symbols:
                names[name] = address
        for path in local_fixture_files():
            record = json.loads(path.read_text())
            pinned = record["inputs"]
            if (pinned["kernelcache_sha256"], pinned["entry"]) != (inputs["kernelcache_sha256"], inputs["entry"]):
                continue
            for entry in record.get("sites", []):
                if not entry.get("evidence"):
                    raise ValueError("Reviewed site requires recorded evidence")
                if entry["native_symbol"] not in names:
                    raise ValueError(f"Reviewed site names a missing native symbol: {entry['native_symbol']}")
                sites[(int(entry["site"], 16) + collection_slide) & fileset_emit.MASK64] = names[entry["native_symbol"]]
        return sites

    fileset_match.matcher_signature = patched_sig
    fileset_match.Matcher.reviewed_records = patched_reviewed_records
    fileset_emit.reviewed_sites = patched_reviewed_sites


class Layout11417(fileset_layout.Layout):
    """Place native __TEXT_EXEC/__KLD/__LAST before retained KEXTs for xnu-11417."""

    def __init__(self, cache, native, closure):
        from kc_image import Image

        self.cache, self.native = cache, native
        self.roots = {s['name']: dict(s) for s in cache.segments}
        self.occupied = []
        self.retained_code = []
        for name, (_, offset) in cache.entries.items():
            if name == 'com.apple.kernel' or (closure is not None and name not in closure):
                continue
            for segment in Image(cache.data, offset).segments:
                if segment['size'] and segment['name'] != '__LINKEDIT':
                    self.occupied.append((segment['va'], segment['va'] + segment['size']))
                if segment['name'] == '__TEXT_EXEC' and segment['filesize']:
                    self.retained_code.append((segment['va'], segment['va'] + segment['filesize'], name))
        self.placements = {}
        self.cursor = align(max(len(cache.data), max(s['va'] + s['size'] - cache.base
                                                     for s in cache.segments)))
        used = self.used('__TEXT')
        self.reserve('__TEXT', self.hole('__PRELINK_TEXT', used))
        room = self.room('__PRELINK_TEXT', self.placements['__TEXT'])
        self.mapped = {'__TEXT': min(self.segment('__TEXT')['size'], room // 0x1000 * 0x1000)}
        if used > self.mapped['__TEXT']:
            raise ValueError(
                f'No room for {used:#x} bytes in __PRELINK_TEXT: {self.mapped["__TEXT"]:#x} bytes of whole pages are free'
            )
        const = self.roots['__DATA_CONST']
        self.reserve('__DATA_CONST', const['va'])
        self.reserve('__LASTDATA_CONST', align(self.end('__DATA_CONST')))

        # xnu-11417 places native __TEXT_EXEC / __KLD / __LAST at the head of __TEXT_EXEC,
        # before the first retained KEXT __TEXT_EXEC.
        code = self.roots['__TEXT_EXEC']
        self.reserve('__TEXT_EXEC', code['va'])
        self.reserve('__KLD', align(self.end('__TEXT_EXEC')))
        self.reserve('__LAST', self.end('__KLD'))
        end_native_code = max(self.end('__KLD'), align(self.end('__LAST')))
        end_kept = max([end_native_code] + [end for begin, end in self.occupied
                                              if code['va'] <= begin < code['va'] + code['size']])
        qcom_exec = next((s for s in native.segments if s['name'] == '__QCOM_EXEC'), None)
        if qcom_exec and qcom_exec['size']:
            cursor = align(end_native_code)
            limit = self.roots['__DATA']['va']
            need = align(qcom_exec['size'])
            hole_va = None
            for begin, end in sorted(self.occupied):
                if end <= cursor or begin >= limit:
                    continue
                if align(cursor) + need <= begin:
                    hole_va = align(cursor)
                    break
                cursor = max(cursor, end)
            if hole_va is None and align(cursor) + need <= limit:
                hole_va = align(cursor)
            if hole_va is None:
                raise ValueError(f'No free __TEXT_EXEC hole for __QCOM_EXEC ({need:#x} bytes)')
            self.reserve('__QCOM_EXEC', hole_va)
            end_kept = max(end_kept, self.end('__QCOM_EXEC'))
        if align(end_kept) > self.roots['__DATA']['va']:
            raise ValueError('Retained kext code would collide with collection data')
        self.roots.pop('__TEXT_BOOT_EXEC', None)
        code['size'] = code['filesize'] = align(end_kept) - code['va']

        self.reserve('__DATA', self.roots['__DATA']['va'])
        link = self.roots['__LINKEDIT']
        for name in ('__LINKINFO', '__LINKEDIT'):
            self.reserve(name, self.allocate(self.segment(name)['size']))
        link['size'] = link['filesize'] = self.cursor - link['fileoff']
        fixup_count = len(cache.fixups()) + len(native.fixups())
        self.table_begin = self.cursor
        self.allocate(align(fixup_count * 2 + len(native.function_starts()) * 10 + 0x10000))
        self.table_end = self.cursor
        link['size'] = link['filesize'] = self.cursor - link['fileoff']
        info = self.roots['__PRELINK_INFO']
        info['va'] = self.allocate(info['size'])
        info['fileoff'] = info['va'] - cache.base
        for name in ('__KLDDATA', '__BOOTDATA'):
            segment = self.segment(name)
            address = self.allocate(segment['size'])
            self.reserve(name, address)
            self.roots[name] = dict(segment, va=address, fileoff=address - cache.base,
                                    filesize=segment['size'])
        for segment in native.segments:
            if segment['name'] in self.placements:
                continue
            if segment['size']:
                raise ValueError(f'Unclassified native segment {segment["name"]}')
            address = self.end('__DATA') if segment['name'] == '__PRELINK_DATA' else self.end('__KLD')
            self.reserve(segment['name'], address)
        self.size = self.cursor
        self.validate()


def sync_outer_cpusubtype(output_path: Path):
    """Align outer MH_FILESET cpusubtype with com.apple.kernel (DarwinBoot ParseKernel check)."""
    data = bytearray(output_path.read_bytes())
    magic, _, top_sub, filetype, ncmds, _, _ = struct.unpack_from('<IIIIIII', data, 0)
    if magic != 0xFEEDFACF or filetype != 0xC:
        return
    pos = 32
    kernel_sub = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, pos)
        if cmd == 0x80000035:
            _vm, fileoff, stroff = struct.unpack_from('<QQI', data, pos + 8)
            end = data.find(b'\x00', pos + stroff, pos + cmdsize)
            if data[pos + stroff:end] == b'com.apple.kernel':
                kernel_sub = struct.unpack_from('<I', data, fileoff + 8)[0]
                break
        pos += cmdsize
    if kernel_sub is not None and top_sub != kernel_sub:
        struct.pack_into('<I', data, 8, kernel_sub)
        raw = bytes(data)
        output_path.write_bytes(raw)
        sha256 = hashlib.sha256(raw).hexdigest()
        report_path = output_path.with_suffix('.json')
        if report_path.exists():
            rep = json.loads(report_path.read_text())
            rep['candidate_sha256'] = sha256
            report_path.write_text(json.dumps(rep, indent=2) + '\n')


def main():
    ap = argparse.ArgumentParser(add_help=False)
    ap.add_argument('--output', type=Path)
    known, _ = ap.parse_known_args()

    install_local_fixtures()
    fileset_layout.Layout = Layout11417
    fileset_segmented.Layout = Layout11417
    rc = emit_prelink.main()
    if (rc in (0, None)) and known.output and known.output.exists():
        sync_outer_cpusubtype(known.output)
    raise SystemExit(0 if rc is None else rc)


if __name__ == '__main__':
    main()
