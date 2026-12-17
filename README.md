# UniXNU-qvanise

<p>
  <img alt="OS" src="https://img.shields.io/badge/OS-iPadOS%2027.2.1%20%26%2018.6.2-0284C7?style=flat-square">
  <img alt="SoC" src="https://img.shields.io/badge/SoC-SM8650%20%C2%B7%20Adreno%20750-6366F1?style=flat-square">
  <img alt="Baseline" src="https://img.shields.io/badge/Baseline-rev%2052%20%C2%B7%2020%2F20%20PASS-059669?style=flat-square">
  <img alt="GPU" src="https://img.shields.io/badge/GPU%20100%25-UBWC%204.0%20%2B%20HW%20Preempt-2563EB?style=flat-square">
  <img alt="120Hz" src="https://img.shields.io/badge/120Hz-Zero--Drop%20120.0%20FPS-0EA5E9?style=flat-square">
  <img alt="DualOS" src="https://img.shields.io/badge/VeloBoot-64G%20DSU%20Picker-1E293B?style=flat-square">
</p>

Reference Qualcomm Snapdragon 8 Gen 3 (`SM8650`, Adreno 750) multi-OS device port for **nubia Pad Pro (`qvanise`)**, supporting both **`iPadOS 27.2.1` (`24B156`, Darwin `25.5.0`)** and **`iPadOS 18.6.2` (`22G100`, Darwin `24.6.0`)** on `arm64e`, published under [VeloXNU](https://github.com/VeloXNU) with `unixnu` ecosystem compatibility.

> **GitHub Topic**: `unixnu` (required for UniXNU device catalog discovery).  
> **Verified Reports**: [**iPadOS 27.2.1 (`rev 52`)**](docs/PROGRESS-REPORT-REV52.md) · [**GPU 100% Report (`rev 46`)**](docs/PROGRESS-REPORT-REV46.md) · [**iPadOS 18.6.2 Zero-Drop (`0x6ba18009`)**](docs/PROGRESS-REPORT-IPADOS18.md)

---

## Supported OS Profiles (Multi-OS Matrix)

| OS Release | Kernel / Build | Status | Hardware Benchmark (`Adreno 750` + `metal2adreno` ABI 11) | Profile & Detailed Report |
| :--- | :--- | :---: | :--- | :--- |
| **`iPadOS 27.2.1`** | `24B156` (`Darwin 25.5.0`, XNU `12377` Native 16KB) | **Default (`rev 52`)** | `20/20` PASS (`0x6bab6677` on 64G DSU: `112.8 FPS` active, `0` faults) · `0x6ba018de` 7-scene + OTA (`5,672` swaps, `119.9` warm `CC_DRAG`) · `0x6ba66d91` (`11,139` swaps, `99.2%` HW preempt) | `kernel/` · [`docs/PROGRESS-REPORT-REV52.md`](docs/PROGRESS-REPORT-REV52.md) · [`rev 46`](docs/PROGRESS-REPORT-REV46.md) |
| **`iPadOS 18.6.2`** | `22G100` (`Darwin 24.6.0`, `xnu-11417.140.69`) | **Zero-Drop 120Hz** | **`0x6ba18009` on 64G DSU**: `CC_DRAG` **`120.0 FPS`** (`0` drops, `8.348 ms` max), `NOTIF_DRAG` **`119.9`** (`0` drops, `95.8` low1), `SPOTLIGHT_PULL` **`119.9`** (`0` drops), `0x6bac40c1` `100%` (`896/896`) HW preempt | [`os/ipados-18.6.2-22G100/`](os/ipados-18.6.2-22G100/) · [`docs/PROGRESS-REPORT-IPADOS18.md`](docs/PROGRESS-REPORT-IPADOS18.md) |

---

## Flagship Highlights (`desktop-common rev 52`)

1. **`VeloBoot` Dual-OS Mini-UEFI Picker & 64 GiB `VELOROOT` DSU (`rev 52`, `0x6bab6677`)**
   - OS-version-agnostic `VeloDsuDiscover` scans dynamic `mVeloDisks[]` slots up to `2048` extents (`472` extents / `16,777,216` 4K blocks / `65,536 MiB` verified live in `0x6bab6677`), paired with [`tools/veloboot-dsu.sh`](tools/veloboot-dsu.sh), `QcomUfs` band isolation, and `QUL_CTRL_REBOOT (0x08)` USB reboot control.
2. **Modular Kernel Extensions (`VeloLoop`), Anti-Bloat `VeloLog` & Biometrics (`rev 51`, `0x6ba018de`)**
   - `VELO_LILU` + `VELO_HUB` (`modules=6`) inject `/private/var/ngpu/velo/dylibs/` runtime closures with **zero Stock `/System/` RootFS edits**, alongside offline `velolog_v1` UFS log quota management and `silead_fp` biometric hardware bring-up (`VELO_BIO`).
3. **iOS / iPadOS 27.2.1 (`24B156`) Native 16KB XNU & `512 KiB` UFS Storage**
   - Native 16KB XNU `12377` backport ([`patches/xnu-12377-16k-backport.patch`](patches/xnu-12377-16k-backport.patch)), `8 GiB` `SHARED_REGION_SIZE_ARM64`, ARMv8 CE SHA-256, and `512 KiB` zero-copy UFS bounce reads (`128 KiB` `vroot` verification).
4. **100% High-Performance Native Metal GPU Stack ([`metal2adreno`](https://github.com/VeloXNU/metal2adreno) `ABI 11`)**
   - DPU 9.2 `UBWC 4.0` direct scanout (`20,000+` cross-process UBWC hits), 4-RB `HFI_FEATURE_PREEMPTION` (`99.2%–100%` HW preempt wins), A750 Descriptor Prefetch, plus newly landed **Adreno 840 (`SM8850` / 18 MiB GMEM)** backend support in `metal2adreno`.

---

## Subsystem Support Matrix (Baseline `rev 46` · Run `0x6ba66d91`)

All core subsystems boot and operate concurrently on real `SM8650` hardware running **`iPadOS 27.2.1 (24B156)`** with **`20 / 20` baseline markers `PASS`**, **`0` panics**, and **`0` SMMU fault beats** (`fsr_final = 0x400`):

| Subsystem | Implementation / Driver | Verified Hardware Evidence (`0x6ba66d91`, `rev 46`) |
| :--- | :--- | :--- |
| **OS & 16KB XNU Core** | `xnu-12377` 16KB backport + `8 GiB` `SHARED_REGION_SIZE_ARM64` + `owner-dataprotect=1` + P-core 3.15 GHz SpringBoard boost | `Darwin Kernel Version 25.5.0`, `RaveB24B156.*OS` / `SystemCryptex` mounted |
| **GPU & Metal (100%)** | [**metal2adreno**](https://github.com/VeloXNU/metal2adreno) (`ABI 11`, Descriptor Prefetch) + 4-RB GMU Preemption + Cross-Process UBWC `0x7104` | `NT01_GMU_PREEMPT ok=1`, `20,000+` `M2A_XPROC_UBWC` hits, `M2A_BB_QUIRK prof=24B156`, `err_total=0`, `fsr_fault_beats=0` |
| **120/144Hz Display & Backlight** | DPU 9.2 UBWC 4.0 direct scanout + DPU VSYNC IRQ (`INTID 115`) + DSI 0 VBlank DCS | `NT01_DPU_MDSS_UBWC dec=0x40030001`, `NT01_DPU_IRQ cnt=18319 emp=0 storm=0 dir=10419` |
| **Physical RAM (>4 GiB)** | [**QcomMemorySetup**](https://github.com/VeloXNU/QcomMemorySetup) (`high-only` 64-slot ADT) | `hw.memsize = 14,211 MiB` (`13.88 GiB`, `+8,067 MiB` adopted, `0 MiB` refused) |
| **Touch, Buttons & Hall Cover** | `NT36532` SPI multi-touch + SPMI/TLMM IRQ dispatcher (`INTID 240` + PDC) | `NT01_BUTTONS ready st=3 tlmm_rc=0/0/0` (`pon`/`volup`/Slide switch/dual Hall cover) |
| **Dual Camera & ISP Bridge** | `CameraProbe` + `Nt01CameraService` + `nt01_camera_bridge.mm` | Dual sensors (`OV13B10` rear / `OV20B40` front): BGRA preview, HEIC/JPEG capture, H.264 video |
| **Audio & Microphone** | 4× `AW88261` + AudioReach + `WCD939x` mic + PAC-safe `AcousticID=2028` (`J820AP` ADT) | Clean production `AID2028` routing (`audio=5`) |
| **Wi-Fi 7** | `Ath12kWifi` (`WCN7850`) + `NativeAES` (`0x8a4`) + CESTA | `NT01_WIFI_POWER complete=22`, `wcn7850 hw2.0` (`en0`), concurrent with Audio/BT/GPU |
| **Bluetooth 5.4** | `QcaBluetooth` (`WCN7850` / `Hamilton`) @ `3.2 Mbaud` + native `bluetoothd` | `NT01_BT ready en=1 err=0` (`3.2 Mbaud`, `BTFW.HAMILTON.2.0.0`), BLE scan active |
| **ADSP SEE Sensors** | `adsp=3` PAS + QRTR + `AppleUSBALSService` + 4-stream SEE HID | `NT01_SENSOR_HID stream=0..3` accepted, `backboardd` ALS adaptive backlight |
| **Storage & Fast Paging** | [**QcomUfs**](https://github.com/VeloXNU/QcomUfs) (`512 KiB` zero-copy bounce reads + `128 KiB` `vroot` batch + ARMv8 CE SHA-256) | `24B156` APFS volume probe + persistent `bindfs` warm LaunchServices store |
| **USB 3-Log & Guard WDT** | [**QcomUsbLink**](https://github.com/VeloXNU/QcomUsbLink) (`QUL1`) + [**uefi-qvanise**](https://github.com/VeloXNU/uefi-qvanise) (`30s/45s` WDT) | Separate `firmware.log`/`kernel.log`/`ios.log`, `2 ms` UBWC snap, compressed `boot-args` |

---

## 120Hz Interactive Performance (7-Phase Suite · `0x6ba66d91`, `rev 46`)

Tested on **`iPadOS 27.2.1 (24B156)`** with **`metal2adreno` `27042b6`** (Descriptor Prefetch `ABI 11`, UBWC 4.0 direct scanout, cross-process UBWC `0x7104`) and **GMU 4-RB FINEGRAIN HW Preemption**:

- **Run Summary (`NT01_BENCH_DONE`)**: **`110.5 FPS` active FPS** · **`119.9 FPS` warm steady-state (`CC_DRAG`)** · **`113.4 FPS` peak phase avg** · `88.5 FPS` overall across `42.91 s` (7-scene suite)
- **Swaps & Stability**: `11,139` total swaps · `min = 8,165 µs` (`8.17 ms`) · `avg = 9,181 µs` (`9.18 ms`) · **`err_total = 0`** · **`to_total = 0`** · **`fsr_fault_beats = 0`** (`fsr_final = 0x400`)

| Interactive Phase | Warm AFPS | Warm Drops (`warm_n`) | Avg FPS (`active`) | `p50` (µs) | `p99` (µs) | `low1_fps` | HW Preempt (`win/opp`) | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | **`116.5`** | `6` (`203`) | `113.4` (`117.0`) | `8,335` | `10,842` | **`39.9`** | **`10 / 10`** | `204 / 206` |
| **`NOTIF_DRAG`** | **`116.8`** | `7` (`257`) | `112.8` (`115.2`) | `8,335` | `17,956` | `32.7` | **`107 / 108`** | `361 / 362` |
| **`SPOTLIGHT_PULL`** | `112.9` | `18` (`290`) | `106.9` (`107.1`) | `8,341` | `24,850` | `28.2` | — | `437 / 438` |
| **`APP_LIB`** | `111.2` | `28` (`354`) | `109.4` (`111.8`) | `8,326` | `38,791` | `17.7` | — | `460 / 462` |
| **`APPLIB_SEARCH`** | **`119.3`** | `1` (`189`) | `92.9` (`116.7`) | `8,333` | `18,385` | `12.6` | — | `282 / 283` |
| **`CC_DRAG`** | **`119.9`** | **`0`** (`252`) | **`113.4`** (`113.8`) | `8,332` | `19,232` | `17.9` | — | `352 / 354` |
| **`APP_OPEN_3`** | `105.8` | `85` (`636`) | `96.1` (`104.4`) | `8,333` | `50,427` | `10.9` | **`3 / 3`** | `742 / 742` |

> See [**`docs/PROGRESS-REPORT-REV46.md`**](docs/PROGRESS-REPORT-REV46.md) and [**`metal2adreno` GPU 100% Report**](https://github.com/VeloXNU/metal2adreno/blob/main/docs/reports/ios27.2.1-adreno750-100pct-rev46.md) for detailed telemetry proof and `rev 45 -> rev 46` comparisons.

---

## Proprietary Firmware Staging (Required Before Building)

This repository contains **zero proprietary vendor or Apple binary blobs**. Before building, extract the vendor firmware files from your own device's stock Android firmware (`proprietary-files.txt`) into e.g. `.cache/vendor-fw/` and run:

```sh
python3 scripts/stage_vendor_firmware.py --firmware-dir .cache/vendor-fw --out-dir kernel
```

This verifies every SHA-256 digest against `proprietary-files.txt` and deterministically generates `kernel/gmu/firmware/FirmwareBytes.inc`, `kernel/gmu/firmware/Nt01ZapImage.h`, and local `.cache/firmware/` staging inputs.

---

## Related Repositories

- Native `Metal.framework` -> Adreno 750 Driver (100% stack): [VeloXNU/metal2adreno](https://github.com/VeloXNU/metal2adreno)
- UEFI & Guard Watchdog (`30s/45s`): [VeloXNU/uefi-qvanise](https://github.com/VeloXNU/uefi-qvanise)
- Generic >4 GiB RAM Adoption: [VeloXNU/QcomMemorySetup](https://github.com/VeloXNU/QcomMemorySetup)
- Portable UFS 4.0 Storage Driver: [VeloXNU/QcomUfs](https://github.com/VeloXNU/QcomUfs)
- Decoupled APPS SMMU Manager: [VeloXNU/QcomAppsSmmu](https://github.com/VeloXNU/QcomAppsSmmu)
- Dual-Mode USB3 & 3-Log Bridge: [VeloXNU/QcomUsbLink](https://github.com/VeloXNU/QcomUsbLink)
- Boot Progress Framebuffer UI: [VeloXNU/VeloBootUI](https://github.com/VeloXNU/VeloBootUI)
- HIL Testbench: [VeloXNU/VeloBench](https://github.com/VeloXNU/VeloBench)
- Multi-Agent Lane Orchestrator: [VeloXNU/VeloKit](https://github.com/VeloXNU/VeloKit)

## License

`BSD-2-Clause-Patent` — see [LICENSE](LICENSE).
