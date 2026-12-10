#!/usr/bin/env python3
"""Generate verified NT01 camera register & hardware tables from ZTE QTI V3.6.2 sensor modules and camera.ko.

Sources read from nt01-firmware-research/dump (git HEAD):
  - vendor/lib64/camera/com.zte.sensormodule.zte_ov13b10_qvanise.bin (Rear sensor 0)
  - vendor/lib64/camera/com.zte.sensormodule.zte_ov20b40_qvanise.bin (Front sensor 1)
  - vendor_dlkm/lib/modules/camera.ko (csiphy_2ph_v2_2_0_reg)
"""
from __future__ import annotations
import argparse
import os
from pathlib import Path
import struct
import subprocess


DEFAULT_DUMP_REPO = os.environ.get("VELO_FIRMWARE_DUMP_REPO", "./vendor-dump")


def git_show(repo: str, path: str) -> bytes:
    return subprocess.check_output(["git", "-C", repo, "show", f"HEAD:{path}"])


def parse_v362_module(data: bytes) -> dict:
    if not data.startswith(b"QTI Chromatix Header") or b"Parameter Parser V3.6." not in data[:0x60]:
        raise ValueError("Unsupported sensor module header")
    n_entries = struct.unpack_from("<I", data, 0xa4)[0]
    entries = [struct.unpack_from("<3I", data, 0xa8 + 12 * i) for i in range(n_entries)]
    sym_off, sym_sz = entries[0][1], entries[0][2]
    pool_off, pool_sz = entries[1][1], entries[1][2]

    syms: dict[int, tuple[str, int, int]] = {}
    order: list[int] = []
    at = sym_off
    stride = 60
    while at + stride <= sym_off + sym_sz:
        sid = struct.unpack_from("<I", data, at)[0]
        name = data[at + 4 : at + 40].split(b"\0")[0].decode("latin1", "replace")
        _, _, off, sz, _ = struct.unpack_from("<5i", data, at + 40)
        syms[sid] = (name, off, sz)
        order.append(sid)
        at += stride

    def val(sid: int) -> bytes:
        _, off, sz = syms[sid]
        return data[pool_off + off : pool_off + off + sz]

    def words(sid: int) -> tuple[int, ...]:
        v = val(sid)
        return struct.unpack(f"<{len(v) // 4}I", v)

    def decode_reg_table(sid: int) -> list[tuple[int, int, int, int, int]]:
        raw = val(sid)
        if len(raw) % 40 != 0:
            raise ValueError(f"regSetting sid={sid} size {len(raw)} not multiple of 40")
        out = []
        ws = struct.unpack(f"<{len(raw) // 4}I", raw)
        for k in range(0, len(ws), 10):
            _, _, addr, dcnt, dat_s, ab, db, op, _, dly_s = ws[k : k + 10]
            if op != 0 or dcnt != 1:
                raise ValueError(f"Unsupported reg op={op} dcnt={dcnt} in sid={sid}")
            dat = words(dat_s)[0]
            dly = words(dly_s)[0] if (dly_s in syms and syms[dly_s][2] >= 4) else 0
            out.append((addr, dat, ab, db, dly))
        return out

    sensor_name = ""
    for s in order:
        if syms[s][0] == "sensorName" and syms[s][2] > 0:
            sensor_name = val(s).split(b"\0")[0].decode("latin1")
            break

    sd = words(1)
    slave_addr = sd[11]
    addr_bytes = sd[12]
    data_bytes = sd[13]
    id_addr = sd[14]
    chip_id = sd[15]
    black_level = sd[127]

    # Power sequences: first two non-empty powerSetting arrays in sensorDriverData context (sid 13/14 or 10/11)
    pwr_sids = [s for s in order if syms[s][0] == "powerSetting" and syms[s][2] >= 12][:2]
    power_up = []
    power_down = []
    for dst, ps in ((power_up, pwr_sids[0]), (power_down, pwr_sids[1])):
        pw = words(ps)
        for k in range(0, len(pw), 3):
            dst.append((pw[k], pw[k + 1], pw[k + 2]))

    res_sid = next(s for s in order if syms[s][0] == "resolutionData")
    res_raw = val(res_sid)
    modes = []
    for m in range(len(res_raw) // 300):
        w = struct.unpack_from("<75I", res_raw, m * 300)
        fps_d = struct.unpack_from("<d", res_raw, m * 300 + 18 * 4)[0]
        sc = words(w[8])
        width, height, bpp = sc[5], sc[6], sc[7]
        modes.append({
            "cfa": w[0],
            "width": width,
            "height": height,
            "bpp": bpp,
            "line_length_pclk": w[11],
            "frame_length_lines": w[12],
            "output_pclk": w[15],
            "fps_milli": int(round(fps_d * 1000.0)),
            "lanes": w[22],
            "is_cphy": 1 if w[23] == 2 else 0,
            "settle": w[25],
            "regs": decode_reg_table(w[30]),
        })

    # Stream On/Off and GroupHold follow regToRealGain in order
    r2g_idx = next(i for i, s in enumerate(order) if syms[s][0] == "regToRealGain")
    ctrl_tables = []
    for i in range(r2g_idx + 1, min(len(order), r2g_idx + 25)):
        s = order[i]
        if syms[s][0] == "regSetting" and syms[s][2] > 0:
            ctrl_tables.append(decode_reg_table(s))
        if len(ctrl_tables) == 4:
            break
    stream_on, stream_off, grp_on, grp_off = ctrl_tables

    init_sid = next(s for s in order if syms[s][0] == "initSettings")
    init_tab_sid = words(init_sid)[2]
    init_regs = decode_reg_table(init_tab_sid)

    tpg_idx = next(i for i, s in enumerate(order) if syms[s][0] == "testPatternData")
    tpg_off_regs = []
    for i in range(tpg_idx + 1, min(len(order), tpg_idx + 12)):
        s = order[i]
        if syms[s][0] == "regSetting" and syms[s][2] > 0:
            tpg_off_regs = decode_reg_table(s)
            break

    return {
        "name": sensor_name,
        "slave": slave_addr,
        "addr_bytes": addr_bytes,
        "data_bytes": data_bytes,
        "id_addr": id_addr,
        "chip_id": chip_id,
        "black_level": black_level,
        "power_up": power_up,
        "power_down": power_down,
        "init": init_regs,
        "stream_on": stream_on,
        "stream_off": stream_off,
        "grp_on": grp_on,
        "grp_off": grp_off,
        "tpg_off": tpg_off_regs,
        "modes": modes,
    }


def parse_csiphy_v220(ko_data: bytes) -> list[tuple[int, int, int, int]]:
    e_shoff = struct.unpack_from("<Q", ko_data, 40)[0]
    e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", ko_data, 58)
    shdrs = [struct.unpack_from("<IIQQQQIIQQ", ko_data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    symtab_idx = next(i for i in range(e_shnum) if shdrs[i][1] == 2)
    strtab_idx = shdrs[symtab_idx][6]
    sym_off, sym_sz, sym_ent = shdrs[symtab_idx][4], shdrs[symtab_idx][5], shdrs[symtab_idx][9]
    str_off = shdrs[strtab_idx][4]
    for off in range(sym_off, sym_off + sym_sz, sym_ent):
        st_name, _, _, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", ko_data, off)
        nm = ko_data[str_off + st_name : ko_data.find(b"\0", str_off + st_name)].decode()
        if nm == "csiphy_2ph_v2_2_0_reg":
            foff = shdrs[st_shndx][4] + st_value
            out = []
            for k in range(st_size // 16):
                r, v, d, t = struct.unpack_from("<4I", ko_data, foff + 16 * k)
                if r == 0 and v == 0 and d == 0 and t == 0:
                    break
                out.append((r, v, d, t))
            return out
    raise ValueError("csiphy_2ph_v2_2_0_reg not found in camera.ko")


def sec_attr() -> str:
    return 'NT01_CAM_CONST_SEC '


def format_regs(name: str, regs: list[tuple[int, int, int, int, int]]) -> str:
    lines = [f"static const {sec_attr()}Nt01CamReg {name}[{len(regs)}] = {{"]
    for addr, val, ab, db, dly in regs:
        if ab != 2 or db != 1 or val > 0xff or dly > 0xff:
            raise ValueError(f"Unexpected reg format in {name}: addr={addr:#x} val={val} ab={ab} db={db} dly={dly}")
        lines.append(f"    {{0x{addr:04x}u, 0x{val:02x}u, {dly}u}},")
    lines.append("};")
    return "\n".join(lines)


def format_pwr(name: str, steps: list[tuple[int, int, int]]) -> str:
    lines = [f"static const {sec_attr()}Nt01CamPowerStep {name}[{len(steps)}] = {{"]
    for seq, val, ms in steps:
        lines.append(f"    {{{seq}u, {val}u, {ms}u}},")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump-repo", default=DEFAULT_DUMP_REPO)
    ap.add_argument("--out-dir", type=Path, default=Path(__file__).resolve().parents[1] / "package")
    args = ap.parse_args()

    ov13 = parse_v362_module(git_show(args.dump_repo, "vendor/lib64/camera/com.zte.sensormodule.zte_ov13b10_qvanise.bin"))
    ov20 = parse_v362_module(git_show(args.dump_repo, "vendor/lib64/camera/com.zte.sensormodule.zte_ov20b40_qvanise.bin"))
    csiphy = parse_csiphy_v220(git_show(args.dump_repo, "vendor_dlkm/lib/modules/camera.ko"))

    header = """/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Auto-generated by src/kernel/scripts/gen-nt01-camera-tables.py from NT01 vendor blobs. Do not edit manually. */
#ifndef NT01_CAMERA_TABLES_H
#define NT01_CAMERA_TABLES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t addr;
    uint8_t value;
    uint8_t delay_ms;
} Nt01CamReg;

typedef struct {
    uint32_t seq_type;   /* 0=MCLK, 2=VANA/VDIG, 3=VIO, 4=VAF, 8=RESET, 10=CUSTOM1 */
    uint32_t value;
    uint32_t delay_ms;
} Nt01CamPowerStep;

typedef struct {
    uint16_t reg_addr;
    uint8_t reg_data;
    uint8_t delay_us;
} Nt01CsiphyReg;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t line_length_pclk;
    uint32_t frame_length_lines;
    uint32_t output_pclk;
    uint32_t fps_milli;
    uint32_t lanes;
    uint32_t settle;
    uint32_t cfa;
    const Nt01CamReg *regs;
    uint32_t reg_count;
} Nt01CamMode;

typedef struct {
    const char *name;
    uint32_t sensor_index;       /* 0=Rear OV13B10, 1=Front OV20B40 */
    uint8_t slave_8bit;
    uint8_t cci_master;          /* 1=Rear (GPIO115/116), 0=Front (GPIO113/114) */
    uint8_t csiphy_index;        /* 3=Rear, 1=Front */
    uint8_t mclk_index;          /* 1=MCLK1 (GPIO101), 4=MCLK4 (GPIO104) */
    uint8_t gpio_mclk;
    uint8_t gpio_reset;
    uint8_t gpio_vana;
    uint8_t gpio_sda;
    uint8_t gpio_scl;
    uint8_t id_addr_bytes;
    uint8_t id_data_bytes;
    uint16_t id_addr;
    uint32_t expected_id;
    uint32_t black_level;
    const Nt01CamPowerStep *power_up;
    uint32_t power_up_count;
    const Nt01CamPowerStep *power_down;
    uint32_t power_down_count;
    const Nt01CamReg *init_regs;
    uint32_t init_count;
    const Nt01CamReg *stream_on_regs;
    uint32_t stream_on_count;
    const Nt01CamReg *stream_off_regs;
    uint32_t stream_off_count;
    const Nt01CamReg *grp_on_regs;
    uint32_t grp_on_count;
    const Nt01CamReg *grp_off_regs;
    uint32_t grp_off_count;
    const Nt01CamMode *modes;
    uint32_t mode_count;
} Nt01CamSensorSpec;

extern const Nt01CamSensorSpec gNt01CamSensors[2];
extern const Nt01CsiphyReg gNt01Csiphy2PhV220[];
extern const uint32_t gNt01Csiphy2PhV220Count;

#ifdef __cplusplus
}
#endif

#endif /* NT01_CAMERA_TABLES_H */
"""

    c_parts = [
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */',
        '/* Auto-generated by src/kernel/scripts/gen-nt01-camera-tables.py. */',
        '#include "Nt01CameraTables.h"',
        '#ifdef __APPLE__',
        '#define NT01_CAM_CONST_SEC __attribute__((section("__DATA_CONST,__const")))',
        '#else',
        '#define NT01_CAM_CONST_SEC',
        '#endif',
        "",
    ]

    for prefix, spec in (("kOv13b10", ov13), ("kOv20b40", ov20)):
        c_parts.append(format_pwr(f"{prefix}PwrUp", spec["power_up"]))
        c_parts.append(format_pwr(f"{prefix}PwrDn", spec["power_down"]))
        c_parts.append(format_regs(f"{prefix}Init", spec["init"]))
        c_parts.append(format_regs(f"{prefix}StreamOn", spec["stream_on"]))
        c_parts.append(format_regs(f"{prefix}StreamOff", spec["stream_off"]))
        c_parts.append(format_regs(f"{prefix}GrpOn", spec["grp_on"]))
        c_parts.append(format_regs(f"{prefix}GrpOff", spec["grp_off"]))
        for idx, m in enumerate(spec["modes"]):
            c_parts.append(format_regs(f"{prefix}Mode{idx}", m["regs"]))
        c_parts.append(f"static const {sec_attr()}Nt01CamMode {prefix}Modes[{len(spec['modes'])}] = {{")
        for idx, m in enumerate(spec["modes"]):
            c_parts.append(
                f"    {{{m['width']}u, {m['height']}u, {m['bpp']}u, {m['line_length_pclk']}u, "
                f"{m['frame_length_lines']}u, {m['output_pclk']}u, {m['fps_milli']}u, "
                f"{m['lanes']}u, {m['settle']}u, {m['cfa']}u, {prefix}Mode{idx}, {len(m['regs'])}u}},"
            )
        c_parts.append("};")
        c_parts.append("")

    c_parts.append(f"const {sec_attr()}Nt01CsiphyReg gNt01Csiphy2PhV220[{len(csiphy)}] = {{")
    for r, v, d, t in csiphy:
        c_parts.append(f"    {{0x{r:04x}u, 0x{v:02x}u, {min(d, 255)}u}},")
    c_parts.append("};")
    c_parts.append(f"const {sec_attr()}uint32_t gNt01Csiphy2PhV220Count = {len(csiphy)}u;")
    c_parts.append("")

    c_parts.append(f"const {sec_attr()}Nt01CamSensorSpec gNt01CamSensors[2] = {{")
    for s_idx, prefix, spec, cci, csi, mclk, g_mclk, g_rst, g_vana, g_sda, g_scl in (
        (0, "kOv13b10", ov13, 1, 3, 1, 101, 15, 10, 115, 116),
        (1, "kOv20b40", ov20, 0, 1, 4, 104, 7, 58, 113, 114),
    ):
        c_parts.append(
            f'    {{"{spec["name"]}", {s_idx}u, 0x{spec["slave"]:02x}u, {cci}u, {csi}u, {mclk}u, '
            f'{g_mclk}u, {g_rst}u, {g_vana}u, {g_sda}u, {g_scl}u, '
            f'{spec["addr_bytes"]}u, {spec["data_bytes"]}u, 0x{spec["id_addr"]:04x}u, 0x{spec["chip_id"]:04x}u, '
            f'{spec["black_level"]}u, '
            f'{prefix}PwrUp, {len(spec["power_up"])}u, {prefix}PwrDn, {len(spec["power_down"])}u, '
            f'{prefix}Init, {len(spec["init"])}u, {prefix}StreamOn, {len(spec["stream_on"])}u, '
            f'{prefix}StreamOff, {len(spec["stream_off"])}u, {prefix}GrpOn, {len(spec["grp_on"])}u, '
            f'{prefix}GrpOff, {len(spec["grp_off"])}u, {prefix}Modes, {len(spec["modes"])}u}},'
        )
    c_parts.append("};")
    c_parts.append("")

    (args.out_dir / "Nt01CameraTables.h").write_text(header)
    (args.out_dir / "Nt01CameraTables.c").write_text("\n".join(c_parts))
    print(f"Generated Nt01CameraTables.h/.c: rear={ov13['name']} modes={len(ov13['modes'])} init={len(ov13['init'])}, front={ov20['name']} modes={len(ov20['modes'])} init={len(ov20['init'])}, csiphy_regs={len(csiphy)}")


if __name__ == "__main__":
    main()
