# iPadOS 18.6.2 (`22G100`) & `metal2adreno` 120Hz Achievement Report (`0x6bac40c1`)

| Field | Value |
| :--- | :--- |
| **Device / SoC / GPU** | nubia Pad Pro (`qvanise`) · Qualcomm Snapdragon 8 Gen 3 (`SM8650`) · Adreno 750 (`0x43051401`) |
| **Target OS & Kernel** | **`iPadOS 18.6.2` (`22G100`, Darwin `24.6.0`, `xnu-11417.140.69`, `arm64e`)** |
| **GPU Stack** | [**`metal2adreno`**](https://github.com/VeloXNU/metal2adreno) (`ABI 11`, DPU 9.2 UBWC 4.0 direct scanout, XProc UBWC `0x7104`, GMU 4-RB FINEGRAIN HW preemption) |
| **Verification Runs** | `v2-p124-rev46-warm2` (`0x6bac40c1`, `2026-12-12`) · **`0x6ba18009` (64 GiB DSU Zero-Drop 120Hz, `2026-12-15`)** |
| **Headline Performance** | **`120.0 FPS` peak (`CC_DRAG`, `0` drops, `low1=119.7 FPS`)** · **`119.9–120.0` warm across `CC_DRAG`/`NOTIF_DRAG`/`SPOTLIGHT_PULL` with `0` warm drops (`0x6ba18009`)** · `0` SpringBoard crashes |
| **GMU HW Preemption** | **`100.0%` (`896 / 896`)** realtime compositor wins (`BOOT_UNLOCK` `96/96`, `NOTIF_DRAG` `800/800`) |
| **SMMU / Timeout Stability** | `to_total = 0` · `fsr_fault_beats = 0` (`fsr_final = 0x400`) · *(QuartzCore `M2A_BB_QUIRK prof=none`)* |

---

## 1. Cross-Generation Native Metal GPU Reuse (`metal2adreno`)

Without rewriting or forking the GPU renderer, the exact same pure-C11 **`metal2adreno`** (`ABI 11`) stack that drives `iPadOS 27.2.1 (24B156)` also runs full-speed `120Hz` desktop compositing on **`iPadOS 18.6.2 (22G100)`**:

- **Zero QuartzCore Private Offset Quirks Required**: `M2A_BB_QUIRK prof=none` (`ca=1/119`), confirming clean Metal API compatibility across iOS 18 and iOS 27.
- **DPU 9.2 UBWC 4.0 Direct Scanout**: `NT01_DPU_MDSS_UBWC dec=0x40030001` with **`5,000+` `M2A_XPROC_UBWC` hits** (`imp=14`) and **`18,283` DPU VSYNC IRQs** (`storm = 0`).
- **GMU 4-RB FINEGRAIN Hardware Preemption**: `NT01_GMU_PREEMPT val=0x5 ok=1 hdr=0xb1040b err=0x0` achieving **`896 / 896` (`100.0%`)** preempt wins against background GPU submissions.

---

## 2. Verified 5-Phase 120Hz Benchmark (`0x6bac40c1`)

- **Run Summary (`NT01_BENCH_DONE`)**: **`105.4 FPS`** overall (`45.80 s`) · **`116.0 FPS` active** · **`120.0 FPS` peak phase FPS**
- **Frame Latency**: `min = 8,226 µs` · `avg = 8,919 µs` · `total_swaps = 7,081` (`to_total = 0`, `fsr_fault_beats = 0`)

| Phase | Avg FPS (`active`) | Warm AFPS (`warm_n`) | Drops (`low1 / tot`) | `p50` (µs) | `p99` (µs) | `low1_fps` | `h16 / h33 / h50` | HW Preempt (`win/opp`) | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | **`119.0`** (`118.9`) | `118.8` (`213`) | `2 / 2` | `8,333` | `10,797` | **`60.0`** | `2 / 0 / 0` | **`96 / 96`** | `214 / 215` |
| **`NOTIF_DRAG`** | `88.8` (`110.4`) | `109.2` (`678`) | `2 / 235` | `8,333` | `140,960` | `5.9` | `20 / 18 / 17` | **`800 / 800`** | `798 / 800` |
| **`APP_LIB`** | **`117.8`** (`117.7`) | **`118.5`** (`973`) | `9 / 20` | `8,318` | `16,044` | **`41.3`** | `11 / 2 / 2` | — | `1,085 / 1,085` |
| **`CC_DRAG`** | **`120.0`** (`119.9`) | **`119.9`** (`1,079`) | **`0 / 0`** | `8,322` | **`10,009`** | **`119.7`** | **`0 / 0 / 0`** | — | **`1,199 / 1,199`** |
| **`HOME_SWIPE`** | **`114.2`** (`114.8`) | **`117.2`** (`897`) | `15 / 45` | `8,323` | `26,839` | `24.5` | `14 / 7 / 4` | — | `1,006 / 1,007` |

> **Notable Highlight**: On `CC_DRAG`, all **`1,199 / 1,199` swaps** hit exact 120Hz cadence (`min = 8,307 µs`, `avg = 8,333 µs`, `max = 8,361 µs`, **`0` dropped frames**, **`low1_fps = 119.7 FPS`**).

---

## 3. Verified Hardware & Kernel Evidence (`0x6bac40c1`)

- **Kernel & Storage Mount**: `Darwin Kernel Version 24.6.0 ... DEVELOPMENT_ARM64_BCM2837`; `disk5s1 mount-complete volume CrystalG22G100.J717J718J720J721OS` + `disk4s1 mount-complete volume CrystalG22G100.J717J718J720J721SystemCryptex`
- **Physical Memory (>4 GiB)**: `QcomMemorySetup: adopted 8067 MiB (3 runs, 0 x 2M L2 blocks, 2065392 x 4K pages), refused 0 MiB, probe_us=557503, hw.memsize=14211 MiB`
- **Display & GPU**: `NT01_DPU_MDSS_UBWC dec=0x40030001` · `NT01_GMU_PREEMPT val=0x5 ok=1 hdr=0xb1040b err=0x0` · `M2A_XPROC_UBWC hits=5000 imp=14` · `NT01_DPU_IRQ b=10 cnt=18283 emp=0 storm=0 dir=8830`
- **Buttons / Dual Hall & USB 3-Log**: `NT01_BUTTONS ready st=3 ... tlmm_rc=0/0/0`, `QcomUsbLink` (`A.qul_fw_log`, `A.usb_log_captured`), Guard Watchdog `30s / 45s` (`A.guard_nt01`).
- **Active Tuning Status**: `err_total = 1` observed in `0x6bac40c1` (resolved in follow-up DSU/sched tuning in `0x6ba18009`).

---

## 4. 64 GiB `VELOROOT` DSU Zero-Drop 120Hz Verification (`0x6ba18009`, `2026-12-15`)

Booting `iPadOS 18.6.2 (22G100)` via `VeloBoot` on the **64 GiB `VELOROOT` DSU (`16,777,216` 4K blocks, `472` extents, `mVeloDisks[]`)** eliminated cold-swap background jitter and achieved **zero warm dropped frames** across primary interactive gestures (`0` SpringBoard crashes, `0` kernel panics):

| Scene (`0x6ba18009`) | Warm AFPS | Warm Drops (`warm_n`) | Warm Max Frame | `low1_fps` | Notes |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **`CC_DRAG`** | **`120.0`** | **`0`** | **`8.348 ms`** | — | Pure locked 120Hz cadence (`8.33 ms` period) |
| **`NOTIF_DRAG`** | **`119.9`** | **`0`** | — | **`95.8`** | `srv_bg = 0/0` (zero background server stalls) |
| **`SPOTLIGHT_PULL`** | **`119.9`** | **`0`** | — | `59.9` | Zero dropped warm frames |
| **`BOOT_UNLOCK`** | **`119.3–119.9`** (`afps`) | — | — | `59.9–79.9` | Clean cold-to-warm transition |

> Raw iPadOS 18.6.2 report exported in [`os/ipados-18.6.2-22G100/reports/ios18-120hz-zero-drop-report.md`](../os/ipados-18.6.2-22G100/reports/ios18-120hz-zero-drop-report.md).
