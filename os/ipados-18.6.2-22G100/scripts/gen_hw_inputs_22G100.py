#!/usr/bin/env python3
"""Generate 22G100 hardware build inputs: root-policies.bin, RootAnchor.c, and BootLogDefaults.c."""
import hashlib
import json
from pathlib import Path
import re
import struct

ROOT = Path('.')
POLICIES = ROOT / 'build/vroot-22G100/policies'
BOOTLOG_C = Path('../nt01-kit/src/kernel/package/BootLog.c')
OUT = ROOT / 'hw/inputs'


def weak_defaults(source: Path) -> str:
    """Generate weak zero definitions for weak_import declarations in BootLog.c."""
    lines = []
    text = source.read_text()
    for line in text.splitlines():
        line = line.strip()
        if not (line.startswith('extern ') and line.endswith('__attribute__((weak_import));')):
            continue
        decl = (
            line[len('extern '):-len('__attribute__((weak_import));')]
            .replace('__attribute__((weak_import))', '')
            .strip()
        )
        call = re.match(r'^(.*?[\s*])([A-Za-z_]\w*)\s*\((.*)\)$', decl)
        if call and '(*' not in decl.split(call.group(2))[0]:
            ret = call.group(1).strip()
            body = (
                '' if ret == 'void' else
                ' return -1;' if ret == 'int' else
                ' return "";' if ret.replace(' ', '') in ('constchar*', 'char*') else
                ' return 0;'
            )
            lines.append(f'__attribute__((weak, visibility("hidden"))) {decl} {{{body} }}')
        else:
            lines.append(f'__attribute__((weak, visibility("hidden"))) {decl};')
    includes = [
        l for l in text.splitlines()
        if l.startswith('#include')
    ]
    named = set(re.findall(r'struct (\w+)', '\n'.join(lines)))
    includes += [
        m.group(0)
        for m in re.finditer(r'^struct (\w+) \{[^;{}]*(?:;[^;{}]*)*\};', text, re.M)
        if m.group(1) in named
    ]
    pragma = ['#pragma clang diagnostic ignored "-Wc23-extensions"']
    return '\n'.join(includes + pragma + lines) + '\n'


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    names = ('OS', 'SystemOS')
    keys = []
    manifests = []
    for name in names:
        d = POLICIES / name
        key = (d / 'trusted-key.bin').read_bytes()
        header = (d / 'manifest.header.bin').read_bytes()
        ver = json.loads((d / 'verification.json').read_text())
        if len(key) != 395 or key[:8] != b'VROOTKEY':
            raise SystemExit(f'{name}: invalid trusted-key.bin (len={len(key)})')
        if len(header) != 544:
            raise SystemExit(f'{name}: expected 544-byte manifest.header.bin, got {len(header)}')
        if header[56:88].hex() != ver['image_sha256']:
            raise SystemExit(f'{name}: manifest header image_sha256 mismatch vs verification.json')
        key_sha = hashlib.sha256(key).hexdigest()
        if ver.get('trusted_key_sha256') != key_sha or header[120:152].hex() != key_sha:
            raise SystemExit(f'{name}: key digest mismatch')
        if not ver.get('real_c_signature_and_block_verification'):
            raise SystemExit(f'{name}: verification.json not verified')
        keys.append(key)
        manifests.append(header)

    if keys[0] != keys[1]:
        raise SystemExit('OS and SystemOS trusted-key.bin differ')
    key = keys[0]

    cursor = 32 + 16 * len(manifests)
    table = bytearray()
    for data in manifests:
        table += struct.pack('<QQ', cursor, len(data))
        cursor += len(data)
    bundle = struct.pack('<8sQQQ', b'VROOTB01', 1, len(manifests), cursor) + table + b''.join(manifests)
    (OUT / 'root-policies.bin').write_bytes(bundle)

    (OUT / 'RootAnchor.c').write_text(
        '#include <stdint.h>\n'
        'const uint8_t verified_root_key[395] = {'
        + ','.join(str(b) for b in key)
        + '};\n'
    )

    bootlog_defaults = weak_defaults(BOOTLOG_C)
    (OUT / 'BootLogDefaults.c').write_text(bootlog_defaults)
    print(f'Generated {OUT}/root-policies.bin ({len(bundle)} bytes), RootAnchor.c, BootLogDefaults.c')


if __name__ == '__main__':
    main()
