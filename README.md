# UniXNU-qvanise

Reference Qualcomm Snapdragon 8 Gen 3 (`SM8650`, Adreno 750) device port for **nubia Pad Pro (`NT01` / `qvanise`)** running iPadOS 27.0.1 (`24A446`, `arm64e`), published under [VeloXNU](https://github.com/VeloXNU) with `unixnu` ecosystem compatibility.

> **GitHub Topic**: `unixnu` (required for UniXNU device catalog discovery).

## Verified Capabilities

- **Memory**: `14,211 MiB` (`13.88 GiB`) via [QcomMemorySetup](https://github.com/VeloXNU/QcomMemorySetup)
- **GPU**: Adreno 750 (`0x43051401`), 36-bit SMMU, `kind=16` GMU handshake, HWSCHED `IOAcceleratorES`, Turnip/Metal desktop acceleration
- **Display & Touch**: `dpu-scanout=2`, 120/144Hz `vsync` pacing, physical `NT36532` SPI multi-touch, hardware buttons & dual Hall cover
- **Wireless & Audio & Sensors**: WCN7850 Wi-Fi 7, Hamilton BT 5.4, 4x AW88261 AudioReach + WCD939x mic, ADSP SEE HID sensors
- **Diagnostics**: `zba1:` compressed `boot-args`, native USB CDC-ACM kernel log (`QcomDwc3`), 2 MiB `RAMCON`

## Proprietary Firmware Staging (Required Before Building)

This repository contains **zero proprietary vendor or Apple binary blobs**. Before building, extract the vendor firmware files from your own device's stock Android firmware (`proprietary-files.txt`) into e.g. `.cache/vendor-fw/` and run:

```sh
python3 scripts/stage_vendor_firmware.py --firmware-dir .cache/vendor-fw --out-dir kernel
```

This verifies every SHA-256 digest against `proprietary-files.txt` and deterministically generates `kernel/gmu/firmware/FirmwareBytes.inc`, `kernel/gmu/firmware/Nt01ZapImage.h`, and local `.cache/firmware/` staging inputs.

## Related Repositories

- UEFI & Guard Watchdog (`30s/45s`): [VeloXNU/uefi-qvanise](https://github.com/VeloXNU/uefi-qvanise)
- Generic >4 GiB RAM adoption: [VeloXNU/QcomMemorySetup](https://github.com/VeloXNU/QcomMemorySetup)
- HIL Testbench: [VeloXNU/VeloBench](https://github.com/VeloXNU/VeloBench)
- Multi-Agent Lane Kit: [VeloXNU/VeloKit](https://github.com/VeloXNU/VeloKit)

## License

`BSD-2-Clause-Patent` — see [LICENSE](LICENSE).
