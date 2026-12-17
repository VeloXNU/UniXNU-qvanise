# iPadOS 27.2.1 (`24B156`) Baseline Progress Report — `desktop-common rev 52`

| Field | Value |
| :--- | :--- |
| **Device / SoC / GPU** | nubia Pad Pro (`qvanise`) · Qualcomm Snapdragon 8 Gen 3 (`SM8650`) · Adreno 750 (`0x43051401`) |
| **Target OS & Kernel** | **`iPadOS 27.2.1` (`24B156`, `arm64e`, Darwin `25.5.0`, XNU `12377` Native 16KB Backport)** |
| **Baseline Revision** | `desktop-common` **`revision 52`** (`2026-12-14`, `nt01-kit` `2f0b461`, promoted by lane `veloboot-dsu64`) |
| **Verification Runs** | **`0x6bab6677`** (`rev 52`, `20 / 20 PASS`) · **`0x6ba018de`** (`rev 51`, `20 / 20 PASS`, `bench-7scenes-smooth`) |
| **GPU Driver Stack** | [`metal2adreno`](https://github.com/VeloXNU/metal2adreno) (`ABI 11`, Descriptor Prefetch + UBWC 4.0 Direct Scanout + 4-RB GMU HW Preemption) |
| **Stability / Guard WDT** | `0` panics · `0` GPU errors · `0` timeouts · `0` SMMU fault beats (`fsr_final = 0x400`) · `WDT 30s/45s` |

---

## 1. Key Capabilities Landed (`rev 46 -> rev 52`)

### A. `VeloBoot` Dual-OS Mini-UEFI Picker & 64 GiB `VELOROOT` DSU (`rev 52`, `0x6bab6677`)

- **OS-Version-Agnostic DSU Slot Discovery**: `VeloDsuDiscover.{c,h}` dynamically scans GPT + Android `lp` metadata (`mVeloDisks[]`, `VELO_DSU_MAX_EXTENTS = 2048` for fragmented `userdata_gsi`), exposing clean Multi-OS picker entries without hardcoded OS versions.
- **64 GiB DSU Live Verification (`0x6bab6677`)**:
  - `VELO_DSU: scanning 2 DSU slot(s) under /metadata/gsi/dsu/`
  - `VELO_DSU: discovered slot=dsu part=userdata_gsi lp_bytes=15792 extents=472 blocks=16777216 (65536 MiB)`
  - `VELO_DSU: ACTIVE! booting iOS from DSU slot=dsu (base4k=0 end4k=16777216, extents=472, image=15503 MiB)`
- **UFS Band Isolation & Host Provisioner**: Parameterized `QcomUfsInternal::resolveDsuSlotAndPart` band isolation and added [`tools/veloboot-dsu.sh`](../tools/veloboot-dsu.sh) for provisioning 64 GiB `VELOROOT` DSU containers.
- **Live Reboot Control Channel**: Added `QUL_CTRL_REBOOT (0x08)` in `QcomUsbLink` (`13bbae1`), enabling deterministic warm reboot commands over USB control endpoints (`qul_runtime_revert_to_debug` / `qul_runtime_set_mode`).

### B. `VeloLoop`, `VeloLog` & `VeloBio` Kernel Stack Integration (`rev 47 -> rev 51`, `0x6ba018de`)

- **Modular Kernel Extension ABI (`VeloLilu` + `VeloHub`)**:
  - `VELO_LILU ready abi=1 hub_abi=1 modules=6` — loads zero-RootFS-edit `/private/var/ngpu/velo/dylibs/` runtime closures (`libVeloSbBgGuard.dylib`, `libVeloMockActivation.dylib`, `libVeloApsdQuiet.dylib`, `libVeloAkdBlock.dylib`) with `kern.hub.*` runtime control parameters (`bgwake.*`, `ota.*`, `log.*`).
- **Offline UFS Log Engine (`VeloLog`)**:
  - `VELO_HUB ctl cmd=log.daemon_start=velolog_v1`, `log.ufs_ok=2820B_msg65535_fold0_cr3_os` (`0x6bab6677`) and `log.quota_ok=77905B_evict0` (`0x6ba018de`).
- **Biometrics Hardware Bring-Up (`VeloBio`)**:
  - `VELO_BIO ready sensor=silead_fp qup=3 avdd_gpio=93 rst_gpio=89 irq_gpio=92`.

---

## 2. Verified Live Hardware Benchmarks

| Run Tag | Baseline Revision | Benchmark Scope | Key Telemetry Results (`fsr_final = 0x400`, `0` faults) |
| :--- | :---: | :--- | :--- |
| **`0x6bab6677`** | **`rev 52`** (`veloboot-dsu64`) | `20 / 20 PASS` + `BOOT_UNLOCK` on 64 GiB DSU | `avg_fps = 113.0` · `active_fps = 112.8` · `peak_phase_fps = 112.9` · `p50 = 8,337 µs` · `797` swaps · `err_total = 0` · `to_total = 0` · `fsr_fault_beats = 0` |
| **`0x6ba018de`** | **`rev 51`** (`bench-7scenes-smooth`) | `20 / 20 PASS` + Full 7-Scene Smooth + VeloOTA E2E (`5,672` swaps) | `NT01_BENCH_2M_DONE avg_fps = 88.3` · `CC_DRAG 119.9 warm_afps (0 warm drops, warm_max = 8,396 µs)` · `APPLIB_SEARCH 117.5` · `NOTIF_DRAG 117.1` · `132/134` HW preempt wins · `ota.e2e_done=bundle_p1_d1_k1_i1` |
| **`0x6ba66d91`** | `rev 46` *(100% GPU milestone)* | `20 / 20 PASS` + 7-Scene Full Report ([`PROGRESS-REPORT-REV46.md`](PROGRESS-REPORT-REV46.md)) | `110.5 FPS` active · `119.9 FPS` warm `CC_DRAG` · `11,139` swaps · `120/121` (`99.2%`) HW preempt |
