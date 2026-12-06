# QcomUfs

Portable JEDEC UFSHCI storage driver + Qualcomm SM8550 platform adaptation + thin IOKit `IOBlockStorageDevice` layer.

Refactored out of `ShengUfs` so Display (`dpu-scanout`), Wi-Fi (`extra` stream `0x1401`), and `apps_smmu` stage-1 management reside cleanly in `src/kernel/drivers/QcomAppsSmmu/`, leaving `QcomUfs` focused strictly on UFS storage, Verified-Root block authentication, persistent Data store, and diagnostic logging.

## Directory Layout

- `include/`: Public C ABI (`QcomUfs.h`).
- `core/`: OS-agnostic UFSHCI transport layout, completion wait policy, command slots/PRDT engine, queue takeover, GPT/manifest parser, Verified-Root table cache, lock-free `VerifiedBlockBitmap`, and 64 KiB-slab `ReadAheadCache`.
- `platform/`: SM8550 GCC clock register definitions (`GccUfs.h`), UFS stream/IRQ constants (`QcomUfsPlatform.h`), and NT01 partition/volume identity checks.
- `iokit/`: Split XNU kernel glue (`QcomUfsTransport.cpp` at `-O2` with `allowDirect` + boot-time Direct DMA self-test `zctest`, `QcomUfsIOKit.cpp` deferred after `IOStorageFamily` at `-O2` with `ReadAheadCache`).
- `bench/`: Android/iOS apples-to-apples disk benchmark (`diskbench_spec.h`, `android_diskbench.c`, `QcomUfsDiskBench.inc` gated by `nt01-disk-bench=1`, `compare_diskbench.py`).
- `tests/`: Host ASan/UBSan C++ unit test suite (`run_host_tests.py`).

## Boot Arguments

- `qcom-ufs-no-direct=1`: Force staged DMA even when Direct DMA (`zc=1`) is supported.
- `qcom-ufs-no-slots=1`: Skip 32-slot WC request list upgrade (keep `list=0`).
- `qcom-ufs-no-upgrade=1`: Skip entire post-handoff transport upgrade.
- `qcom-ufs-ra-mib=<0..128>`: Configure `ReadAheadCache` size in MiB (default `32`, `0` disables).
- `vroot-bitmap=<0|1>`: Enable/disable per-window Verified-Root verified-block bitmap (default `1`).
- `nt01-disk-bench=1`: Enable kernel-thread VFS disk benchmark (`NT01_DISKBENCH os=ios ...`).
