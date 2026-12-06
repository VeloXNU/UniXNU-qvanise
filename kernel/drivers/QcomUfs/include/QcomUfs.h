// SPDX-License-Identifier: BSD-2-Clause-Patent
// Public C ABI of the QcomUfs storage driver (zero Display / Wi-Fi / SMMU symbols).
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Storage window, persistent Data store, diagnostic log, and telemetry C ABI
// consumed by SourceStorage, SourceRootBinding, BootLog, NativeRamBlock, and Nt01Hwsched.
extern volatile uint32_t native_ufs_probe_calls;
extern volatile uint32_t native_ufs_matched;
extern volatile uint32_t native_ufs_mapped;
extern volatile uint32_t native_ufs_status;
extern volatile uint32_t native_ufs_probe_requested;
extern volatile uint32_t native_ufs_root_step;
extern const char *volatile native_ufs_root_failure;
extern volatile uint32_t native_ufs_cap;
extern volatile uint32_t native_ufs_version;
extern volatile uint32_t native_ufs_hcs;
extern volatile uint32_t native_ufs_hce;
extern volatile uint32_t native_ufs_utrl_ready;
extern volatile uint32_t native_ufs_uic_status;
extern volatile uint32_t native_ufs_uic_result;
extern volatile uint32_t native_ufs_slots;
extern volatile uint32_t native_ufs_list_mode;
extern volatile uint32_t native_ufs_irq_mode;
extern volatile uint64_t native_ufs_irq_sleeps;
extern volatile uint64_t native_ufs_irqs;
extern volatile uint32_t native_ufs_blocks_published;
extern volatile uint64_t native_ufs_block_reads;
extern volatile uint64_t native_ufs_block_failures;
extern volatile uint64_t native_ufs_verified_blocks;
extern volatile uint64_t native_ufs_verified_hits;
extern volatile uint64_t native_ufs_verify_ticks;
extern volatile uint64_t native_ufs_read_ticks;
extern volatile uint32_t native_ufs_integrity_failures;
extern volatile uint64_t native_ufs_vroot_wired_bytes;

extern volatile uint64_t native_ufs_store_rd_ops;
extern volatile uint64_t native_ufs_store_rd_ticks;
extern volatile uint64_t native_ufs_store_wr_ops;
extern volatile uint64_t native_ufs_store_wr_ticks;
extern volatile uint64_t native_ufs_store_sync_ops;
extern volatile uint64_t native_ufs_store_sync_ticks;
extern volatile uint64_t native_ufs_store_max_ticks;

void native_ufs_set_zero_copy(int on);
void native_ufs_set_spin(uint32_t us);
unsigned native_ufs_store_mode(void);
int native_ufs_store_open(uint64_t blocks, uint64_t *firstLba, const char **why);
int native_ufs_store_read(uint64_t rel, uint32_t blocks, void *dst);
int native_ufs_store_write(uint64_t rel, uint32_t blocks, const void *src);
int native_ufs_store_write_cached(uint64_t rel, uint32_t blocks, const void *src);
int native_ufs_store_sync(void);
unsigned native_ufs_store_gpt_check(void);

int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

int native_ufs_log_open(uint64_t *firstLba, uint64_t *blocks, const char **why);
int native_ufs_log_write(uint64_t rel, uint32_t blocks, const void *src);
uint64_t native_ufs_export_blocks(void);
int native_ufs_export_write(uint64_t rel, uint32_t blocks, const void *src);
int native_ufs_log_sync(void);
int native_ufs_log_panic(void);

int native_ufs_dme_get(uint32_t attribute, uint32_t selector, uint32_t *value);
void native_ufs_slot_stats(uint32_t *slots, uint32_t *peak, uint64_t *waits);
void native_ufs_progress_text(char *out, size_t size);
void native_ufs_stats_text(char *out, size_t size);
void nt01_ufs_pid1_snapshot(uint32_t out[16]);

#ifdef __cplusplus
}
#endif
