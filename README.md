# UniXNU-qvanise

<p>
  <img alt="OS" src="https://img.shields.io/badge/OS-iPadOS%2027.0.1%20(24A446)-0284C7?style=flat-square">
  <img alt="SoC" src="https://img.shields.io/badge/SoC-SM8650%20%C2%B7%20Adreno%20750-6366F1?style=flat-square">
  <img alt="Baseline" src="https://img.shields.io/badge/Baseline-rev%2045%20%C2%B7%2020%2F20%20PASS-059669?style=flat-square">
  <img alt="120Hz" src="https://img.shields.io/badge/120Hz%20Interactive-109.9%20FPS%20Active-2563EB?style=flat-square">
  <img alt="Blobs" src="https://img.shields.io/badge/Proprietary%20Blobs-Zero-1E293B?style=flat-square">
</p>

Reference Qualcomm Snapdragon 8 Gen 3 (`SM8650`, Adreno 750) device port for **nubia Pad Pro (`qvanise`)** running iPadOS 27.0.1 (`24A446`, `arm64e`), published under [VeloXNU](https://github.com/VeloXNU) with `unixnu` ecosystem compatibility.

> **GitHub Topic**: `unixnu` (required for UniXNU device catalog discovery).  
> **Full Milestone Report**: See [**`docs/PROGRESS-REPORT-REV45.md`**](docs/PROGRESS-REPORT-REV45.md) for the complete `rev 32 -> rev 45` promotion history, kernel telemetry verification, and open verification notes.

---

## Subsystem Support Matrix (Baseline `rev 45` · Run `0x6ba7519e`)

All core subsystems boot and operate concurrently on real `SM8650` hardware with **`20 / 20` baseline markers `PASS`**, **`0` panics**, and **`0` SMMU fault beats** (`fsr_final = 0x400`):

| Subsystem | Implementation / Driver | Verified Hardware Evidence (`0x6ba7519e`, `rev 45`) |
| :--- | :--- | :--- |
| **Physical RAM (>4 GiB)** | [**QcomMemorySetup**](https://github.com/VeloXNU/QcomMemorySetup) (`high-only` 64-slot ADT) | `hw.memsize = 14,211 MiB` (`13.88 GiB`, `+8,067 MiB` adopted, `0 MiB` refused, `probe = 2.93s`) |
| **GPU & Metal** | [**metal2adreno**](https://github.com/VeloXNU/metal2adreno) (Pure C11 `Metal2Adreno.bundle`) + 32/36-bit GMU `kind=16` + HWSCHED | Adreno 750 (`0x43051401`), 12-slot LRU UBWC shadow, `nt01-gpu-owbwa=1` LLCC, `err_total = 0`, `to_total = 0`, `fsr_fault_beats = 0` |
| **120/144Hz Display & Backlight** | `dpu-scanout=2`, DPU VSYNC IRQ, `IOMobileFramebuffer ilk=3`, DSI 0 VBlank DCS | Hardware `INTID 115` (`MDP_SSPP_TOP0_INTR bit 27`, `18,316` IRQs, `storm = 0`), HS backlight synchronized to `INTF_1` VBlank |
| **Touch, Buttons & Hall Cover** | `NT36532` SPI multi-touch + SPMI/TLMM IRQ dispatcher (`INTID 240` + PDC) | `NT01_BUTTONS ready st=3 tlmm_rc=0/0/0` (`pon`/`volup`/Slide switch/dual Hall cover `AH1898`) |
| **Dual Camera & ISP Bridge** | `CameraProbe` + `Nt01CameraService` + `nt01_camera_bridge.mm` | Dual sensors (`OV13B10` rear / `OV20B40` front): BGRA preview, HEIC/JPEG capture, H.264 video, front/rear switching |
| **Audio & Microphone** | 4× `AW88261` + AudioReach + `WCD939x` mic + PAC-safe `AcousticID=2028` (`J820AP` ADT) | Clean production `AID2028` routing, `amps=f svc=1 mic=9 cap=7` |
| **Wi-Fi 7** | `Ath12kWifi` (`WCN7850`) + `NativeAES` (`0x8a4`) + CESTA | `NT01_WIFI_POWER complete=22`, `wcn7850 hw2.0` (`en0`), concurrent with Audio/BT/GPU |
| **Bluetooth 5.4** | `QcaBluetooth` (`WCN7850` / `Hamilton`) @ `3.2 Mbaud` + native `bluetoothd` | `NT01_BT ready en=1 err=0` (`UART14` `3.2 Mbaud`, `BTFW.HAMILTON.2.0.0`), BLE scan active (`err=0/0`) |
| **ADSP SEE Sensors** | `adsp=3` PAS + QRTR + `AppleUSBALSService` + 4-stream SEE HID | `NT01_SENSOR_HID stream=0..3` accepted, `backboardd` ALS readback & adaptive backlight control |
| **Storage & Warm Boot** | [**QcomUfs**](https://github.com/VeloXNU/QcomUfs) (`239 GiB` Data) + persistent `bindfs` UUID + warm LaunchServices | Cross-boot LaunchServices store preservation + `VOL_CAP_INT_ATTRLIST` (`bindfs`) |
| **USB 3-Log & Diagnostics** | [**QcomUsbLink**](https://github.com/VeloXNU/QcomUsbLink) (`QUL1`) + `zba1:` compressed `boot-args` | Separate `firmware.log` (`0xD7EC0000`) / `kernel.log` / `ios.log`, LZ4 lossless screenshots, up to `4095 B` `boot-args` |
| **UEFI & Brick-Safe Guard** | [**uefi-qvanise**](https://github.com/VeloXNU/uefi-qvanise) (Project Mu + TOML `boot-args` + Guard WDT) | Ephemeral `fastboot boot` + fixed Guard Watchdog (`WDT_BARK_MS=30000`, `WDT_BITE_MS=45000`) |

---

## 120Hz Interactive Performance (Run `0x6ba7519e`, `rev 45`)

Tested end-to-end under the automated interactive gesture benchmark on `Adreno 750` with `Metal2Adreno` (`f954ae7`), hardware DPU VSYNC IRQs (`INTID 115`), interrupt-driven GMU MSGQ fence wakeups, and `CPUFreq` auto-revote:

- **Overall Summary (`NT01_BENCH_DONE`)**: **`90.7 FPS`** average over `20.41 s` · **`109.9 FPS` active FPS** · **`112.7 FPS` peak phase FPS**
- **Frame Latency**: `min = 7,869 µs` (`7.87 ms`) · `avg = 9,257 µs` (`9.26 ms`) · `total_swaps = 4,399` · `err_total = 0` · `to_total = 0` · `fsr_fault_beats = 0`

| Interactive Phase | FPS | Active FPS | `p50` Frame (µs) | `p95` Frame (µs) | `p99` Frame (µs) | Swaps (`ret / sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | `100.1` | `100.3` | `8,336` | — | `49,847` | `180 / 180` |
| **`NOTIF_DRAG`** | **`112.7`** | `112.5` | `8,328` | `8,613` | `21,628` | `370 / 371` |
| **`APP_LIB`** | `107.2` | **`112.9`** | `8,333` | `8,428` | `13,731` | `421 / 421` |
| **`CC_DRAG`** | `108.7` | `108.9` | `8,333` | `8,408` | `29,874` | `323 / 324` |

> See [**`docs/PROGRESS-REPORT-REV45.md`**](docs/PROGRESS-REPORT-REV45.md) and [**`metal2adreno` 120Hz Report**](https://github.com/VeloXNU/metal2adreno/blob/main/docs/reports/ios27.0.1-adreno750-120hz-rev45.md) for the full milestone breakdown.

---

## Proprietary Firmware Staging (Required Before Building)

This repository contains **zero proprietary vendor or Apple binary blobs**. Before building, extract the vendor firmware files from your own device's stock Android firmware (`proprietary-files.txt`) into e.g. `.cache/vendor-fw/` and run:

```sh
python3 scripts/stage_vendor_firmware.py --firmware-dir .cache/vendor-fw --out-dir kernel
```

This verifies every SHA-256 digest against `proprietary-files.txt` and deterministically generates `kernel/gmu/firmware/FirmwareBytes.inc`, `kernel/gmu/firmware/Nt01ZapImage.h`, and local `.cache/firmware/` staging inputs.

---

## Related Repositories

- Native `Metal.framework` -> Adreno 750 Driver: [VeloXNU/metal2adreno](https://github.com/VeloXNU/metal2adreno)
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
