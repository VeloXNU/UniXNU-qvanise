# iPadOS 27 / SM8650 (`qvanise`) Baseline Achievement Report — `desktop-common rev 45`

| Field | Value |
| :--- | :--- |
| **Device / SoC / GPU** | nubia Pad Pro (`qvanise`) · Qualcomm Snapdragon 8 Gen 3 (`SM8650`) · Adreno 750 (`0x43051401`) |
| **Target OS** | `iPadOS 27.0.1` (`24A446`, `arm64e`, XNU `12377`) |
| **Baseline Revision** | `desktop-common` **`revision 45`** (`2026-12-09`) |
| **Verification Run** | `0x6ba7519e` (`20 / 20` baseline markers `PASS`) |
| **Stability Counters** | `0` panics · `0` GPU errors · `0` timeouts · `0` SMMU fault beats (`fsr_final = 0x400`) |
| **Guard Watchdog** | Fixed `WDT_BARK_MS = 30000`, `WDT_BITE_MS = 45000` (ephemeral `fastboot boot` only) |

---

## 1. Milestone Progression (`rev 32` -> `rev 45`)

Between `rev 32` and `rev 45`, `UniXNU-qvanise` completed full physical memory adoption, migrated desktop rendering cleanly onto native pure-C11 `Metal2Adreno`, replaced monolithic USB debug capture with `QcomUsbLink` (`QUL1`), brought up dual cameras, stabilized warm `bindfs` + LaunchServices persistence, enabled hardware DPU VSYNC 120Hz interactive rendering, and finalized clean production audio + microphone routing (`AID2028`):

| Revision | Lane | Run Tag | Key Milestone & Verified Changes |
| :---: | :--- | :---: | :--- |
| **rev 32** | `qcom-memsetup` | `0x6ba44631` | `QcomMemorySetup` high-only 64-slot ADT: `hw.memsize` raised from `6,144 MiB` to **`14,211 MiB` (`13.88 GiB`)**, `+8,067 MiB`, `refused = 0 MiB` |
| **rev 33** | `fix-smc-ufs-p1` | `0x6ba69e03` | SMC & UFS Stage-1 stability fixes |
| **rev 34–35** | `m2a-144hz-r33` / `m2a-fix-flicker-r34` | `0x6ba67acd`, `0x6bac4664` | Promoted native `Metal2Adreno` (`M2ADevice`) as default desktop Metal plugin + direct lossless USB framebuffer snap + prelink headroom + flicker/blur/color-swap fixes |
| **rev 36** | `qcom-usblink-r35` | `0x6ba3fed2` | **`QcomUsbLink` (`QUL1`)**: UEFI RAMCON `firmware.log` (`0xD7EC0000`), independent 3-log multiplex (`firmware.log`/`kernel.log`/`ios.log`), raw LZ4 screen capture, per-slot snapshot stride tracking, heap-allocated bridge runtime |
| **rev 37** | `m2a-r36-opt` | `0x6ba20b9a` | W1C clear GPU SMMU FSR + first DPU direct handoff synchronization |
| **rev 38** | `dsi0-bl-sync-r37` | `0x6ba702aa` | Synchronized DSI 0 high-speed backlight DCS commands to `INTF_1` VBlank (`VFP`) with clean BLLP arming |
| **rev 39–40** | `m2a-120hz-r38-int` / `m2a-120hz-r41` | `0x6ba32b88`, `0x6ba95207` | 120Hz `Metal2Adreno` pipeline (GMEM overlap, pipelined SYSMEM clear, immutable `noCopy` BO dcache elision, `ca-triple-buffer=1`) |
| **rev 41** | `perf-icon-settings-r39` | `0x6ba74224` | Fixed `bindfs` deterministic `f_uuid`/times + `VOL_CAP_INT_ATTRLIST` and warm LaunchServices store preservation (`com.apple.lsd.firstboot`) across boots |
| **rev 42** | `cam-r41` | `0x6ba1ad46` | **iOS 27 / iPadOS 27 Camera Stack**: `CameraProbe` + `Nt01CameraService` + `nt01_camera_bridge.mm` supporting `OV13B10` rear / `OV20B40` front sensors (BGRA preview, HEIC/JPEG photo, H.264 video, front/rear switch) + heap-allocated `camRailRes` |
| **rev 43** | `int-120hz-v2` | `0x6baeb050` | **Interactive 120Hz V2**: SM8650 DPU VSYNC IRQ (`INTID 115`, `MDP_SSPP_TOP0_INTR bit 27`), interrupt-driven GMU MSGQ fence wakeups, GICD SPI-IPI SMP race fix, `nt01-gpu-owbwa=1` LLCC, `IOMobileFramebuffer ilk=3 FrameInfo`, `CPUFreq` auto-revote, Backboardd UBWC shadow + dirty-rect resolve blit |
| **rev 44** | `app-open-120hz` | `0x6bad6376` | Expanded `Metal2Adreno` UBWC shadow table to 12 LRU slots and preserved large-surface GMEM residency for 120Hz app-open transitions |
| **rev 45** | `audio-mic-fix` | `0x6ba7519e` | **Production Audio & Mic Routing**: clean `AID2028` routing + PAC-safe arm64e `AcousticID=2028` shim + `J820AP` root `compatible` ADT prepend (`amps=f svc=1 mic=9 cap=7`) |

---

## 2. Interactive 120Hz Benchmark & Telemetry (`0x6baeb050` vs `0x6ba7519e`)

Both `rev 43` (`0x6baeb050`) and the latest `rev 45` (`0x6ba7519e`) full-stack runs complete the automated interactive gesture suite with zero GPU errors, zero timeouts, and zero SMMU fault beats:

| Metric | `rev 43` (`0x6baeb050`) | `rev 45` (`0x6ba7519e`) |
| :--- | :---: | :---: |
| **Overall Benchmark FPS (`NT01_BENCH_DONE`)** | `89.2 FPS` (`20.72 s`) | **`90.7 FPS`** (`20.41 s`) |
| **Active Interactive FPS (`active_fps`)** | `109.0 FPS` | **`109.9 FPS`** |
| **Peak Phase FPS** | `108.5 FPS` (`CC_DRAG`) | **`112.7 FPS`** (`NOTIF_DRAG`) |
| **Min / Avg Frame Time** | `7,940 µs` / `9,349 µs` | **`7,869 µs` / `9,257 µs`** |
| **Total Completed Swaps** | `4,580` (`drop_vs_submit = 0`) | **`4,399`** (`drop_vs_submit = 0`) |
| **Errors / Timeouts / SMMU Fault Beats** | `0` / `0` / `0` (`fsr = 0x400`) | **`0` / `0` / `0` (`fsr = 0x400`)** |

### Per-Phase Breakdown on `rev 45` (`0x6ba7519e`)

| Phase | Avg FPS | Active FPS | `p50` (µs) | `p95` (µs) | `p99` (µs) | `low1_fps` | `h16 / h33 / h50` | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | `100.1` | `100.3` | `8,336` | `25,017` | `49,847` | `19.9` | `13 / 7 / —` | `180 / 180` |
| **`NOTIF_DRAG`** | **`112.7`** | `112.5` | `8,328` | `8,613` | `21,628` | `29.8` | `16 / 2 / 0` | `370 / 371` |
| **`APP_LIB`** | `107.2` | **`112.9`** | `8,333` | `8,428` | `13,731` | `9.4` | `7 / 3 / 3` | `421 / 421` |
| **`CC_DRAG`** | `108.7` | `108.9` | `8,333` | `8,408` | `29,874` | `12.8` | `9 / 3 / 3` | `323 / 324` |

---

## 3. Verified Concurrent Subsystem Telemetry (`0x6ba7519e`, `rev 45`)

All 20 A-line gate markers passed (`A.guard_nt01`, `A.bootargs_from_toml`, `A.uefi_handoff`, `A.qul_fw_log`, `A.early_bsd`, `A.ufs_probe`, `A.ufs_mounted`, `A.initrd_recorded`, `A.pid1_selected`, `A.pid1_el0`, `A.pid1_svc`, `A.pid1_release_ok`, `A.sde_observed`, `A.display_route`, `A.gpu_gst1`, `A.gpu_hfi_table`, `A.gpu_tcm_loaded`, `A.backboardd_uiw1`, `A.springboard_uiw1`, `A.usb_log_captured`), with synchronized subsystem bring-up confirmed directly in `kernel.log`:

- **Memory**: `QcomMemorySetup: adopted 8067 MiB (3 runs, 0 x 2M L2 blocks, 2065392 x 4K pages), refused 0 MiB, probe_us=2927540, hw.memsize=14211 MiB`
- **Display VSYNC**: `NT01_DPU_IRQ ... cnt=18316 emp=0 storm=0 dir=4194 early=0`
- **Audio & Mic**: `NT01_AUDIO ready st=60 status=0 amps=f lock=0 err=0 smmu=7 bus=3000021 svc=1 mic=9 cap=7 ms=2399`
- **Wi-Fi 7**: `NT01_WIFI_POWER result=22 forward=22 votes=21` → `complete=22`
- **Bluetooth 5.4**: `NT01_BT ready en=1 err=0 prod=19 soc=40170200 rom=200 patch=43fb baud=3200000 fw=BTFW.HAMILTON.2.0.0-00613-PATCHZ-1.35836.5.36233.6 owners=3`
- **Sensors**: `NT01_SENSOR_HID stream=0..3 ... first_report=accepted`
- **Buttons & Dual Hall Cover**: `NT01_BUTTONS ready st=3 spmi=0x70010000 apids=896 pon=533 volup=559 pdc=0xc slide=0 hall=0/0 tlmm_rc=0/0/0`
- **Camera Pipeline**: `NT01_CAM step=0 gpu_fences=2/2` (`352` camera trace events recorded cleanly)

---

## 4. Open Physical & Human-in-the-Loop Verification Notes

While all automated telemetry, boot gates, and 120Hz benchmarks pass cleanly on `rev 45`, a few physical human-interaction checks remain pending hands-on manual testing:
- Physical 4-way handheld orientation rotation, palm-over-ALS dimming test, and magnetic Smart Cover lid close/open test.
- Physical side button / mute slide switch actuation feel test.
- Manual Bluetooth A2DP headset pairing and playback check (`BT` controller + extended BLE scanning are already verified error-free).
