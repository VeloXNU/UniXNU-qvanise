// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public C ABI for Qualcomm APPS SMMU (arm-smmu-qcom @ 0x15000000).
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_APPS_SMMU_PHYS          0x15000000ULL
#define QCOM_APPS_SMMU_SIZE          0x000d0000ULL

#define QCOM_APPS_SMMU_DPU_WINDOW    0x10000000U
#define QCOM_APPS_SMMU_DPU_SLOTS     4U
#define QCOM_APPS_SMMU_DPU_SLOT_BYTES (32U << 20)

typedef struct QcomAppsSmmuDiag {
  uint32_t id1;
  uint32_t id2;
  uint32_t slot;
  uint32_t bank;
  uint32_t pages;
  uint32_t smr;
  uint32_t s2cr;
  uint32_t cbar;
  uint32_t cba2r;
  uint32_t sctlr;
  uint32_t gfsr;
  uint32_t fsr;
  const char *stage;
  const char *error;
} QcomAppsSmmuDiag;

// Maps the APPS SMMU MMIO window once (idempotent) and returns its kernel VA, or 0 on failure.
uintptr_t qcom_apps_smmu_map(void);

// Returns the maximum DMA physical address end supported by APPS SMMU IDR2 (and controller width).
uint64_t qcom_apps_smmu_dma_limit(uintptr_t smmu_va, bool wide);

// True if [phys, phys + bytes) lies within APPS SMMU address width and controller width.
bool qcom_apps_smmu_host_reachable(uintptr_t smmu_va, uint64_t phys, uint64_t bytes, bool wide);

// Verifies the bootloader-installed stream mapping without mutating SMMU registers.
bool qcom_apps_smmu_verify_stream_firmware(uintptr_t smmu_va, uint16_t stream_id, bool wide,
                                           uint64_t dma_phys, uint64_t dma_bytes,
                                           volatile uint32_t *record_out, uintptr_t *cb_va_out,
                                           uint64_t *dma_limit_out, const char **why_out);

// Plans and programs a VA64 bypass context bank for `stream_id`. Caller must quiesce stream traffic first.
bool qcom_apps_smmu_bypass_stream(uintptr_t smmu_va, uint16_t stream_id, uint32_t report[3],
                                  uint64_t dma_phys, uint64_t dma_bytes, QcomAppsSmmuDiag *diag_out);

// Probes bootloader DPU streams (0x1c00/0x1c02) and installs Stage-1 scanout tables if dpu-scanout != 0.
void qcom_apps_smmu_setup_dpu(uintptr_t smmu_va);

// Installs the 128 MiB WCN7850 / endpoint DMA Stage-1 window if wifi >= 2.
void qcom_apps_smmu_setup_extra(uintptr_t smmu_va, uint32_t reserved_bank);

// Legacy C ABI symbols consumed by NativeLegacyDisplay, WifiProbe, BootLog, and Nt01Hwsched.
extern volatile uint32_t native_ufs_extra_stream;
extern uint8_t *native_ufs_extra_va;
extern volatile uint32_t native_ufs_extra_uncached;
extern volatile uint32_t native_ufs_extra_iova;
extern volatile uint32_t native_ufs_extra_bytes;
extern volatile uint32_t native_ufs_extra_atos[8];
extern volatile uint32_t native_ufs_dpu_smmu[24];
extern volatile uint32_t native_ufs_dpu_state;
extern volatile uint32_t native_ufs_dpu_check[8];

uint32_t native_ufs_dpu_live(unsigned reg);
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);
int native_ufs_extra_fault(uint32_t *out);

#ifdef __cplusplus
}
#endif
