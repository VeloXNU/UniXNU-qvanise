# UniXNU-qvanise Agent Guidelines

1. **Zero Proprietary Blobs**: Never commit `.bin`, `.mbn`, `.mdt`, `.tlv`, `FirmwareBytes.inc`, `Nt01ZapImage.h`, IPSWs, or kernelcaches. Always stage vendor firmware locally via `scripts/stage_vendor_firmware.py`.
2. **Hardware Safety**: Keep `WDT_BARK_MS=30000`, `WDT_BITE_MS=45000`, and `fastboot boot`-only execution via `VeloBench` / `VeloKit`.
3. **No Personal Paths or Serials**: Parameterize build host, device serial, and local cache directories through environment variables (`VELO_MAC_HOST`, `VELO_DEVICE_SERIAL`, `VELO_CORE_ROOT`) or Git-ignored `local.toml`.
4. **Migration Note**: Shared SM8650 platform abstractions (TLMM/PDC/SPMI, ADSP PAS, CPU topology) and generic drivers (`Adreno750`, `QcomWcn7850`, `Sm8650DpuDisplay`) are incubating here for Phase-2 extraction into `VeloXNU/UniXNU-sm8650-common` and component repositories.
