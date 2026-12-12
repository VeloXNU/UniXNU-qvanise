# iPadOS 27.2.1 (`24B156`) & GPU 100% Stack Achievement Report — `desktop-common rev 46`

| Field | Value |
| :--- | :--- |
| **Device / SoC / GPU** | nubia Pad Pro (`qvanise`) · Qualcomm Snapdragon 8 Gen 3 (`SM8650`) · Adreno 750 (`0x43051401`) |
| **Target OS & Kernel** | **`iPadOS 27.2.1` (`24B156`, `arm64e`, Darwin `25.5.0`, XNU `12377` Native 16KB Backport)** |
| **Baseline Revision** | `desktop-common` **`revision 46`** (`2026-12-12`) |
| **Verification Run** | **`0x6ba66d91`** (`20 / 20` baseline markers **`PASS`**) |
| **GPU Driver Stack** | [**`metal2adreno`**](https://github.com/VeloXNU/metal2adreno) `27042b6` (**100% stack**, `ABI 11`, Descriptor Prefetch + UBWC 4.0 + GMU 4-RB Preemption) |
| **120Hz Interactive Result** | **`119.9 FPS` warm steady-state (`CC_DRAG`, `0` warm drops)** · **`110.5 FPS` active** · `11,139` swaps |
| **Stability / Guard WDT** | `0` panics · `0` GPU errors · `0` timeouts · `0` SMMU fault beats (`fsr_final = 0x400`) · `WDT 30s/45s` |

---

## 1. Two Landmark Milestones in `rev 46`

### Pillar A — High-Performance 100% Adreno 750 Native Metal GPU Stack (`metal2adreno` `27042b6`)

1. **DPU 9.2 UBWC 4.0 Direct Scanout & Cross-Process UBWC (`0x7104` / `0x7103`)**:
   - Enabled hardware-compressed `TILE_3 + UBWC 4.0` directly across DPU 9.2 display scanout (`NT01_DPU_MDSS_UBWC dec=0x40030001`), large `PixelFormatView` objects, and `cpp >= 1` Shared 2D textures.
   - Wired cross-process UBWC registry selector `0x7104` alongside DPU selector `0x7103` and dedicated lockless handoff connection `0x4148` for `2 ms` on-demand snapshot linear sync (`NT01_ADRENO_UBWC_SNAP ok=1 wait_ms=2`), achieving **`20,000+` `M2A_XPROC_UBWC` hits** (`imp=26`) in a single run.
2. **GMU 4-RB FINEGRAIN Hardware Preemption (`HFI_FEATURE_PREEMPTION`)**:
   - Enabled `HFI_FEATURE_PREEMPTION` (`fid=2`, 4 ringbuffers), relocated `ctxq` GMU VA to `0x64000000`, and wired per-RB `HOST2GMU` doorbells (`1<<(2+rbIdx)`).
   - Realtime `backboardd` submissions preempt heavy background workloads with **`99.2%` (`120 / 121`)** win rate (`NOTIF_DRAG` `107/108`, `BOOT_UNLOCK` `10/10`, `APP_OPEN_3` `3/3`).
3. **A750 Descriptor Prefetch (`ABI 11`) + Full Feature Closure**:
   - Fixed the `ir3` preamble prefetch synchronization barrier to re-enable A750 hardware descriptor prefetch (`ABI 11`), completing support for ASTC, Stitched Libraries, `16 B` IOSurface alignment wrappers, Compute per-dispatch `ir3_driver_params_cs`, GMEM `gid=10` `FLUSH_PER_OVERLAP` optimization, and `iPadOS 27.2.1 (24B156)` QuartzCore quirks (`M2A_BB_QUIRK prof=24B156`).

### Pillar B — `iOS / iPadOS 27.2.1 (24B156)` Native 16KB XNU & Storage/Scheduler Optimizations

1. **Native 16KB XNU `12377` Backport & `24B156` OS Upgrade**:
   - Backported the native 16KB XNU `12377` changeset ([`patches/xnu-12377-16k-backport.patch`](../patches/xnu-12377-16k-backport.patch)), expanded `SHARED_REGION_SIZE_ARM64` to **`8 GiB`** for the `24B156` dyld shared cache (`DSC`), retargeted all `24B156` kernel/driver patch descriptors (`iogpu-accel`, `legacy-display`, `hid-device`, `usb-xdci`, `usb-xhci`, `software-aes`), and updated APFS `ObservedVolumeIds` + `B2699B82-5727-43D2-A1F3-B1E5FF359056` root matching.
2. **UFS `512 KiB` Zero-Copy Bounce Reads & ARMv8 Crypto**:
   - Switched UFS transfers to `512 KiB` single-command zero-copy bounce reads with `128 KiB` `vroot` verification batches (and whole-object `<=128 KiB` `vnode_pagein`), enabled ARMv8 Crypto Extensions (CE) SHA-256 in kernel `register_crypto`, and unified root volume identity (`native_union_identity`, `owner-dataprotect=1`).
3. **Interactive CPU & Shell Prioritization**:
   - Eliminated XNU-12377 `thread_select` P-core tiering livelock assertions, boosted SpringBoard shell workers onto 3.15 GHz big cores, and added multi-scene phase split telemetry (`NT01_PHASE_SPLIT`) distinguishing warm steady-state from cold-launch overhead.

---

## 2. `rev 45` (`iPadOS 27.0.1`) vs `rev 46` (`iPadOS 27.2.1` + GPU 100%)

| Dimension | `rev 45` (`0x6ba7519e`) | `rev 46` (`0x6ba66d91`) |
| :--- | :--- | :--- |
| **Target OS Build** | `iPadOS 27.0.1` (`24A446`) | **`iPadOS 27.2.1` (`24B156`, Darwin `25.5.0`)** |
| **XNU Base / DSC Region** | Standard 16K bring-up | **Native 16KB Backport + `8 GiB` `SHARED_REGION_SIZE_ARM64`** |
| **Display Scanout & XProc UBWC** | `Metal2Adreno` `f954ae7` (12-slot LRU UBWC shadow) | **DPU 9.2 UBWC 4.0 Direct Scanout + Cross-Process UBWC `0x7104` (`20,000+` hits)** |
| **GMU Scheduling** | Single-queue IRQ wakeups | **4-RB `HFI_FEATURE_PREEMPTION` + per-RB Doorbells (`120/121` = `99.2%` wins)** |
| **Descriptor Prefetch / Shader ABI** | `ABI 9` | **`ABI 11` with A750 Descriptor Prefetch Enabled** |
| **UFS / Crypto Paging** | `QcomUfs` Direct DMA | **`512 KiB` Single-Cmd Zero-Copy Bounce + `128 KiB` `vroot` Batch + ARMv8 CE SHA-256** |
| **Interactive Test Coverage** | 4 phases (`20.41 s`, `4,399` swaps) | **7 phases (`42.91 s`, `11,139` swaps) · `110.5 FPS` active · `119.9 FPS` warm steady-state** |
| **Errors / Timeouts / SMMU Faults** | `0 / 0 / 0` (`fsr=0x400`) | **`0 / 0 / 0` (`fsr=0x400`)** |

---

## 3. Verified 7-Phase 120Hz Telemetry (`0x6ba66d91`)

| Phase | Warm AFPS | Warm Drops (`warm_n`) | Warm Max (µs) | Avg FPS (`afps`) | `p50` (µs) | `p99` (µs) | `low1_fps` | `h16 / h33 / h50` | HW Preempt (`win/opp`) | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | **`116.5`** | `6` (`203`) | `33,340` | `113.4` (`117.0`) | `8,335` | `10,842` | **`39.9`** | `4 / 1 / 0` | **`10 / 10`** | `204 / 206` |
| **`NOTIF_DRAG`** | **`116.8`** | `7` (`257`) | `33,341` | `112.8` (`115.2`) | `8,335` | `17,956` | `32.7` | `10 / 2 / 0` | **`107 / 108`** | `361 / 362` |
| **`SPOTLIGHT_PULL`** | `112.9` | `18` (`290`) | `58,368` | `106.9` (`107.1`) | `8,341` | `24,850` | `28.2` | `41 / 2 / 1` | — | `437 / 438` |
| **`APP_LIB`** | `111.2` | `28` (`354`) | `108,340` | `109.4` (`111.8`) | `8,326` | `38,791` | `17.7` | `12 / 5 / 1` | — | `460 / 462` |
| **`APPLIB_SEARCH`** | **`119.3`** | `1` (`189`) | `16,677` | `92.9` (`116.7`) | `8,333` | `18,385` | `12.6` | `10 / 1 / 1` | — | `282 / 283` |
| **`CC_DRAG`** | **`119.9`** | **`0`** (`252`) | **`8,356`** | **`113.4`** (`113.8`) | `8,332` | `19,232` | `17.9` | `4 / 3 / 1` | — | `352 / 354` |
| **`APP_OPEN_3`** | `105.8` | `85` (`636`) | `83,348` | `96.1` (`104.4`) | `8,333` | `50,427` | `10.9` | `49 / 12 / 9` | **`3 / 3`** | `742 / 742` |

### Key Kernel Log Excerpts (`0x6ba66d91`, Sanitized)

- **Kernel & Volume Identity**: `Darwin Kernel Version 25.5.0 ... DEVELOPMENT_ARM64_BCM2837`; `disk5s1 mount-complete volume RaveB24B156.J817J818J820J821OS`, `disk4s1 mount-complete volume RaveB24B156.J817J818J820J821SystemCryptex`
- **Memory**: `QcomMemorySetup: adopted 8067 MiB ... hw.memsize=14211 MiB`
- **DPU UBWC & VSYNC IRQ**: `NT01_DPU_MDSS_UBWC dec=0x40030001 stat=0x103e->0x103e ctrl2=0x3->0x3 pred=0x1->0x1` · `NT01_DPU_IRQ b=10 cnt=18319 emp=0 storm=0 dir=10419 early=0 hw=0x0 st=0x0`
- **GMU 4-RB Preemption**: `NT01_GMU_PREEMPT val=0x5 ok=1 hdr=0xb1040b err=0x0`
- **24B156 QuartzCore & Cross-Process UBWC**: `M2A_BB_QUIRK prof=24B156 w=0x7 patch=0x6e42 ca=1/127` · `M2A_XPROC_UBWC hits=20000 imp=26` · `NT01_ADRENO_UBWC_SNAP req=7 done=7 ok=1 wait_ms=2`
- **Connectivity & Peripherals**: `NT01_WIFI_POWER complete=22` · `NT01_BT ready en=1 err=0 baud=3200000` · `NT01_SENSOR_HID stream=0..3 ... first_report=accepted` · `NT01_BUTTONS ready st=3 ... tlmm_rc=0/0/0`
