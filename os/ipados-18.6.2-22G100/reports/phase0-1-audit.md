# iPadOS 18.6.2 (`22G100`) / NT01 Phase 0 & Phase 1 Audit Report

**Generated**: 2026-12-09
**Workspace (Linux)**: `./`
**Build Staging (Mac)**: `user@mac-build-host:/Volumes/data/nt01-ipados18/`
**Safety Isolation**: Read-only on `nt01-kit/`, `nt01-unixnu/`, `metal2adreno/`. Zero UFS writes, zero device flashing.

---

## 1. Phase 0: IPSW & Stock KernelCache Verification

- **IPSW**: `iPad_Pro_M4_18.6.2_22G100_Restore.ipsw` ([manifest_summary.json](ipsw/22G100/manifest_summary.json))
  - URL: `https://updates.cdn-apple.com/2025SummerFCS/fullrestores/093-20862/BF8D92CD-F191-40D3-B49E-7D875A47CE30/iPad_Pro_M4_18.6.2_22G100_Restore.ipsw`
  - Selected Identity: `iPad16,3` (`DeviceClass=j717ap`, `RestoreBehavior=Erase`, `ApChipID=0x8132` (`33074`), `ApBoardID=0x08` (`8`))
- **Fetched Boot Components (via HTTP Range, no full 8.5 GiB DMG download yet)**:
  - `KernelCache` (`kernelcache.release.ipad16`): decompressed size `70,991,872` bytes, `sha256: d17ee95c8785810f0cb1515f194d5480ce9d9d3f73ec4597fecdc66500b988c6`
  - **Exact Kernel Banner**: `Darwin Kernel Version 24.6.0: Tue Jul 15 21:52:39 PDT 2025; root:xnu-11417.140.69~16/RELEASE_ARM64_T8132`
  - `DeviceTree.j717ap.im4p`: `59,208` bytes
  - `StaticTrustCache` (`043-18695-102.dmg.aea.trustcache`): IM4P payload `72,552` bytes (`sha256: cea3d5d0b502fca01ca22d5124e20ce940ff15d9329c5900389e4fbeb1314cf3`)
  - `Cryptex1,SystemTrustCache` (`043-19485-102.dmg.aea.trustcache`): IM4P payload `2,304` bytes (`sha256: f3bf7e588914a25932381ca56529107d9bb35a22eb0095a215d8149c7b5152dc`)
- **Deferred DMGs (Phase 2, metadata recorded only)**:
  - `OS`: `043-18695-102.dmg.aea` (`6,979,321,856` bytes, sha384 `d818066d2cee134552664ab4c3957eca8bf802549890bc7e436224d2608d681686e0cad2cb8866662b56cb47538dfc5a`)
  - `Cryptex1,SystemOS`: `043-19485-102.dmg.aea` (`1,677,721,600` bytes, sha384 `3bfb451b85609aaf596fd8cb4b7b0350cf6ecf110e291f06825d23a1e9e30b81483a573afc6acb844ae29b5ce9381871`)
- **Fileset & KEXT Coverage**:
  - `297` fileset entries (`MH_FILESET`, `cputype=0x100000c`, `cpusubtype=0x2` `arm64e`).
  - `30/31` required `roots` KEXTs present; only `com.apple.iokit.IOHIDEventDriver` is absent (`iPad16,3` uses `IOHIDFamily`, `AppleHIDTransport*`, `AppleTopCaseHIDEventDriver`).
  - `com.apple.driver.AppleMobileFileIntegrity` (`v1.0.5`, `AppleSecurityExtension=1`): `__TEXT_EXEC 0xfffffe00095ba720..0xfffffe00095e10f8`, `_PrelinkKmodInfo 0xfffffe000b24baa8`, chained start offset `+0x25cf464`. Disassembly check for `early_security_init` deferred to Phase 1C `XnuPrelink`.

---

## 2. Phase 1A: XNU Source & 74-Patch Strict Replay

- **XNU Base**: Exact Apple OSS match `xnu-11417.140.69` (`43a90889846e00bfb5cf1d255cdc0a701a1e05a4`), shallow-cloned at `./src/xnu-11417.140.69`.
- **Ported & Verified Patch Series**: [series](patches/xnu-11417/series) (**74 patches**)
  - `69` `core-arm64e` patches (54 clean, 6 fuzz-C1 canonicalized, 8 manually ported including `bcm2837-machine-config.patch` without `12377`-only `config_ucoredump`/`config_memory_microstackshot`, `native-4k-user-abi.patch`, `fileset-unmapped-call.patch`, `native-union-readdir-eof.patch`).
  - `2` `soc-sm8550` patches (`sheng-platform-power.patch`, `native-smp-secondary.patch`, applied clean).
  - `1` `os` patch (`zzz-boot-progress.patch`, 1 `sleh.c` hunk adapted to `11417` `user_fault_in_self_restrict_mode`; placed after `sheng-platform-power.patch`).
  - `3` `darwin26-*` patches **DROPPED (`DROP_NOT_NEEDED`)** (`darwin26-syscalls.patch`, `darwin26-kpi.patch`, `darwin26-shared-region.patch`) because `22G100` uses native Darwin `24.6.0` (`xnu-11417.140.69`) directly!
  - `2` `xnu-11417` build-compatibility fixes added during Phase 1B:
    - #73 `fix-11417-shared-region-peek-api.patch`: removes `12377`-only `vm_page_grab_prime()` and 13th `NULL` argument to `vm_fault_page()` in `shared_region_pager_peek()`.
    - #74 `fix-11417-pmap-uat-stub.patch`: adds `uat_bootstrap()` stub alongside `sart_bootstrap()` in `osfmk/arm/pmap/pmap.c` when Apple private `<arm64/ppl/uat.h>` is absent.
- **Verification**: Fresh worktree `.verify-wt` at `43a9088` replayed **74/74** patches with plain `git apply` (NO `-C1`), `0` errors, `0` diff vs `.port-wt`.

---

## 3. Phase 1B: Base XNU Mac Build (`DEVELOPMENT_ARM64_BCM2837`)

- **Build Script**: [build_base_xnu_mac.sh](scripts/build_base_xnu_mac.sh)
- **OS Profile**: [profile.toml](profiles/ipados-18.6.2-22G100/profile.toml)
- **Key Build Environment Adjustments**:
  - Updated `libdispatch` (`libdispatch-1521.140.2`, commit `934ff27e48ab7a6ee799442c5f19ebbb990567e8`) and `libplatform` (`libplatform-349.140.6`, commit `8b02fc711d41a40477bfe857dd39755f250d1d7e`) to match the `xnu-11417.140.69` / Sequoia `15.6` firehose header contract (`firehose_stream_memory_wifi` / no `firehose_stream_metric`).
  - Restored omitted `EXTERNAL_HEADERS/TrustCache/*.h` from `xnu-8796.101.5` (`prepare-xnu-source.py`).
  - Isolated `xcrun` / `ld-classic` shim pointing to Mac's `ld64-956.6` (`arm64-apple-darwin20.0.0-ld`) for `-Wl,-threaded_starts_section` under Xcode 27.0 (`27A266a`).
- **Verified Output on Mac**:
  - File: `/Volumes/data/nt01-ipados18/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped`
  - Size: `23M` (`__TEXT=1,490,944`, `__DATA=1,163,264`, total VM segments `24,559,616`)
  - `file`: `Mach-O 64-bit executable arm64e` (includes `__TEXT,__thread_starts`, `__PRELINK_*`, `LC_UNIXTHREAD pc=0xfffffff007498488`)
  - Banner: `Darwin Kernel Version 24.6.0: Wed Dec  9 12:04:19 CST 2026; jlw:ios-obj/DEVELOPMENT_ARM64_BCM2837`
  - `sha256`: `f4460625c32c3e49a987fb6131ebfb23e4b9fdd1996fc3310ae81c9f64414dd8`

---

## 4. Scoped NT01 Board Patch Matrix (from `patch-audit.json`)

Per user decision (**Minimal Display + GPU + UFS + PMGR bring-up only** — validate 120Hz fluidity cleanly without peripheral distractions):

### A. Explicitly Deferred / Skipped (`9` patches)
- **Wi-Fi / Bluetooth / Audio / AppSync**:
  - `zzyd-sheng-audio-addon-mount.patch`
  - `sheng-wifi-launchd-cache.patch`, `sheng-wifi-association-event.patch`, `nt01-wifi/IOUserClient.patch`, `nt01-wifi/kern_exec.patch`
  - `sheng-bluetooth-runtime.patch`, `sheng-bluetooth-exit-diagnostic.patch`
  - `sheng-appsync-runtime.patch`, `sheng-appsync-user-trust.patch` (defer until sideload testing is needed)

### B. Minimal Bring-up & Performance Track (`30 + 11 = 41` patches)
- **QEMU Bring-up Subset (Zero hardware dependency)**:
  - `zzzz-sheng-ipados27-bringup.patch` (generic `owner-*`, `IOUserClient` display hooks, `sleh` / `vm_*` fixes; omit hardware-only assumptions as needed), `vmwait-dyld-pager-source-release.patch`, `zzye-sheng-cpu-idle.patch`, `macos-verbose-text-console.patch`, plus core `nt01-boot-perf/*`, `nt01-bootargs/*`, `nt01-perf/*`, and minimal checkpoint/identity patches (`nt01-early-bsd*`, `nt01-selected-root-identity.patch`, `nt01-pid1-*`, `nt01-exec-steps.patch`, `nt01-correlate-display-startup.patch`). Note many static `CONFLICT` markers in [patch-audit.json](reports/patch-audit.json) were cascading against `zzz-boot-progress.patch` / `zzzz-sheng-ipados27-bringup.patch`.
- **Real Hardware Minimal Track (UFS + PMGR + 120Hz Display + Adreno 750 GPU)**:
  - `source-storage-runtime.patch` (generic UFS), `zzyf-sheng-amp.patch` + `nt01-recount-cpu-kind-capacity.patch` + `nt01-sdt-capability.patch` (SM8650 big.LITTLE), `sheng-platform-sleep.patch` (PMGR / power), `zzzzzz-*` latency/trace helpers as needed.

---

## 5. Recommended Next Steps

1. **Phase 1C — QEMU Bring-up (`qemu-system-aarch64`, Zero Risk / No UFS Touch)**:
   - Rebuild base `xnu-11417` with `XNU_KERNEL_CHAINED_FIXUPS=1`, run `XnuPrelink` (`emit_prelink.py`) against the 30 `22G100` stock KEXTs in `ipsw/22G100/kernelcache.decompressed`, and fix any KPI/symbol or AMFI `early_security_init` gaps.
   - Boot the prelinked `22G100` kernel on `qemu-system-aarch64` (`virt`) up to `bsd_init` / VirtIO block (`22G100` `OS` + `SystemOS` DMG images on host disk, leaving tablet UFS untouched) through `launchd` and CPU-rendered UI.
2. **Phase 1D — Minimal NT01 Hardware Port**:
   - Port the scoped UFS + PMGR + 120Hz Display + Adreno 750 GPU patches onto `xnu-11417` (`metal2adreno` + `NT01` kit in isolated branch/worktree).
3. **Phase 2 — Dual-Root UFS Test**:
   - Design an isolated second APFS/userdata root slot (leaving existing iPadOS 27 `sda12` intact) and run `plugbench` frame-drop comparison on 120Hz Desktop / Control Center / Notification Center.
