# `ipados-18.6.2-22G100` OS Profile for `qvanise` (`SM8650`)

This directory contains the read-only, blob-free source definitions, XNU `11417.140.69` patch series, hardware overrides, bring-up/packing scripts, and audit reports for running **`iPadOS 18.6.2` (`22G100`, Darwin `24.6.0`, `arm64e`)** on **nubia Pad Pro (`qvanise`, Snapdragon 8 Gen 3 / Adreno 750)** using the shared **`metal2adreno`** native Metal GPU stack.

> **Hardware Report**: See [**`../../docs/PROGRESS-REPORT-IPADOS18.md`**](../../docs/PROGRESS-REPORT-IPADOS18.md) and [**`metal2adreno` iPadOS 18.6.2 Report**](https://github.com/VeloXNU/metal2adreno/blob/main/docs/reports/ipados18.6.2-adreno750-120hz.md).

## Layout

| Path | Contents |
| :--- | :--- |
| [`profile.toml`](profile.toml) | UniXNU Format-2 OS profile pinning `xnu-11417.140.69`, Apple OSS feeds (`libpthread-536`, `libdispatch-1521.140.2`, `libplatform-349.140.6`), prelink roots, ADT identity, and volume UUIDs |
| [`patches/xnu-11417/`](patches/xnu-11417/) | Full `75`-patch series ported cleanly to `xnu-11417.140.69` |
| [`patches/hw/`](patches/hw/) | SM8650 hardware integration patches (`nt01-11417-hw.patch`, QUD `0001..0004`, and `nt01-11417-port-wt-delta.patch`) |
| [`overrides/`](overrides/) | Driver & guard overrides (`ShengHidInput`, `Nt01MuEntry.S`, `BootUiTraceProbe.c`) |
| [`scripts/`](scripts/) | Cross-host build, IPSW metadata fetch, prelink emission, and hardware pack scripts (`.py` / `.sh`) |
| [`bench-scripts/`](bench-scripts/) | Interactive touch/gesture reproducibility scripts (`repro_4scenes_hitch_long.txt`, `repro_5scenes_home_swipe.txt`) |
| [`fixtures/`](fixtures/) | `fileset-22G100-symbols.json` symbol table fixture |
| [`reports/`](reports/) | Phase 0/1/1C QEMU bring-up audit reports & `patch-audit.json` |

## Zero-Blob Reproduction Note

No Apple IPSW files, decrypted `.dmg` images, `kernelcache`, or `trustcache` binaries are stored here. Fetch the upstream Apple OSS tags pinned in [`profile.toml`](profile.toml) and supply your own legally obtained `iPad_Pro_M4_18.6.2_22G100_Restore.ipsw` when staging payloads locally.
