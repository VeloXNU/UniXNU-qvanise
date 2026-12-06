# QcomAppsSmmu

Standalone Qualcomm `apps_smmu` (ARM SMMUv2 / MMU-500, physical base `0x15000000`) Stage-1 translation, stream-bypass takeover, and endpoint DMA window module.

Extracted from the monolithic `ShengUfs` driver so storage (`QcomUfs`), display (`NativeLegacyDisplay`), and PCIe/Wi-Fi (`WifiProbe` / WCN7850) share one decoupled, hardware-agnostic SMMU adapter without cross-module coupling.

## Responsibilities

- **Stream-bypass takeover (`SmmuTakeover.h`)**: Safe stream-match slot and top-down VA64 context-bank planning and readback verification (`arm-smmu-qcom` bypass quirk).
- **Firmware attribute & width verification (`FirmwareAttributes.h`)**: Validates pre-programmed firmware SMMU bypass state and computes hardware `IDR2` address width limits (`UAS` / `IAS` / `OAS`).
- **Display DPU Stage-1 window (`0x1c00` / `0x1c02`)**: Probes bootloader display streams and configures 4 x 32 MiB Stage-1 L3 scanout slots at `0x10000000` while identity-mapping `0x80000000..0xffffffff` (`dpu=2`, `dpu-scanout>=1`).
- **Endpoint 32-bit DMA window (`0x1401`)**: Allocates a 128 MiB contiguous DMA arena mapped at IOVA `0x10000000` using 2 MiB Stage-1 blocks with ATOS verification (`wifi>=2`).
- **Legacy C ABI compatibility**: Exports both `qcom_apps_smmu_*` APIs and `native_ufs_dpu_*` / `native_ufs_extra_*` symbols.
