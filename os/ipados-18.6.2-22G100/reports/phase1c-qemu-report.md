# Phase 1C Report: iPadOS 18.6.2 (22G100) `xnu-11417` QEMU Prelink Bring-Up

Date: 2026-12-09  
Scope: Isolated bring-up under `./` (`iPad16,3` / `j717ap` / `xnu-11417.140.69` / `arm64e`). Hardware queues (`fastboot`, device UFS, `nt01 promote`) remain completely untouched.

---

## 1. Strict 75-Patch Replay & Isolation Verification

- **Base commit**: `43a90889846e00bfb5cf1d255cdc0a701a1e05a4` (`xnu-11417.140.69`, Darwin `24.6.0`)
- **Series**: `./patches/xnu-11417/series` (`75` patches, including `#73 fix-11417-shared-region-peek-api.patch`, `#74 fix-11417-pmap-uat-stub.patch`, `#75 fix-arm64-platform-sleep-hook.patch`)
- **Replay check**:
  - Created detached `.verify-wt` from `43a90889846e00bfb5cf1d255cdc0a701a1e05a4`.
  - Applied all `75/75` patches with plain `git apply` (no `-C1` or fuzz): **0 errors**.
  - `diff -ruN --exclude=.git --exclude=BUILD .verify-wt .port-wt`: exit code `0`, `0` bytes diff.
  - Cleaned up `.verify-wt` immediately after check.

---

## 2. XNU Kernel Variants Built on Mac (`arm64e`, iOS 18.0)

Both variants link the 5 core archives (`libcorecrypto_kernel_noasm-namespaced.a`, `libpthread_kernel.a`, `libArmVirtPlatform.a`, `libArmDTPlatform.a`, `libArmCpu.a`) built via `./scripts/build_qemu_xnu_mac.sh`:

| Variant | Output | SHA-256 | Role |
|---|---|---|---|
| **Variant A** (`standalone-qemu`, sealed via `seal_source_crypto_11417.py`) | `./build/qemu-standalone/kernel.macho` | `30fd721ee78b1172882f68b1112beb7515c0307008455fafbd38fc34c5d379df` | Baseline QEMU EL1 / VM / corecrypto POST smoke verification |
| **Variant B** (`fileset-prelink-input`, `XNU_KERNEL_CHAINED_FIXUPS=1`) | `./build/qemu-fileset-input/mach.development.bcm2837.unstripped.noctf` | `0927b8a829b1ba56b8c4cced85718e3fa10b382ac93f6035c9d75e7134a5748c` | Native input for `XnuPrelink` fileset coalescing with `22G100` stock KEXTs |

### Variant A QEMU Verification
- Booted with `AAVMF_CODE.fd` + `UniXNU.efi` + `DarwinBoot.efi` under `qemu-system-aarch64 -M virt,virtualization=off,secure=off,gic-version=3 -accel tcg -cpu cortex-a710 -m 2048 -smp 1 -device ramfb`.
- Live `_msgbufp` capture passed `pmap_startup()`, `vm_page_bootstrap: 58425 free pages`, `VM bootstrap done`, `IOKit IOMD setownership ENABLED`, `ATM subsystem is initialized`, `OSLog stream verification: 0`, `_source_corecrypto14_status = 0x0` (corecrypto POST passed), halting at expected standalone boundary `panic: image4 interface not available`.

---

## 3. `xnu-11417` Fileset Prelink (`emit_prelink_11417.py`) & DarwinBoot Handoff Fixes

Three iOS 18 / `xnu-11417`-specific incompatibilities against the upstream `xnu-12377` tooling were resolved inside `./scripts/emit_prelink_11417.py` and `./ipsw/22G100/trustcache.bundle` without modifying `nt01-unixnu/`:

1. **Kernel-first `__TEXT_EXEC` placement (`Layout11417`)**:
   - `xnu-11417` (`osfmk/arm64/arm_vm_init.c`) derives `segPLKTEXTEXECB` from `segLASTB + segSizeLAST` and requires `segKCTEXTEXECB <= segLASTB`.
   - `Layout11417` places native `__TEXT_EXEC` (`0xfffffff0081cc000`, `0x938000`), `__KLD` (`0xfffffff008b04000`, `0x4000`), and `__LAST` (`0xfffffff008b08000`, `0x0`) at the head of `__TEXT_EXEC` before retained KEXTs, rather than after KEXTs.
2. **Outer `MH_FILESET` `cpusubtype` synchronization (`sync_outer_cpusubtype`)**:
   - Stock `22G100` sets outer `MH_FILESET` `cpusubtype = 0x2`, while inner `com.apple.kernel` has `0xc0000002`. `DarwinBoot.c:257` rejects mismatched 32-bit `cpusubtype` values with `EFI_LOAD_ERROR`.
   - `emit_prelink_11417.py` synchronizes offset `+8` to `0xc0000002` and updates `candidate_sha256` in `kernel.json`.
3. **Multi-cache TrustCache wrapper (`./ipsw/22G100/trustcache.bundle`)**:
   - `DarwinBoot` `ValidTrustCaches` (`DarwinBoot.c:418-444`) requires `<uint32 count, uint32 offsets[count]>` before v2 payloads (rejecting bare payloads with `EFI_COMPROMISED_DATA`).
   - Packed `StaticTrustCache.bin` (`72,552 B`, `3,022` entries) and `Cryptex1_SystemTrustCache.bin` (`2,304 B`, `95` entries) with header `(2, 12, 72564)` -> `74,868 B`.

### `prelink-22G100` Output Summary
- Output: `./build/prelink-22G100/kernel.macho` (`85,508,096 B`, `sha256: 8c5ca541437630169cacefd59697148efa6b0423a968dce42a83fd5735917eb6`)
- Metadata: `./build/prelink-22G100/kernel.json`
- Closure: `37` entries (`266` unselected entries dropped)
- Rebindings: `40,216` KEXT branches rebound (`1` unmapped), `43,662` KEXT pointers rebound (`297` unmapped), `94,059` native chain sites, `1,801` stubbed calls across `28` owners (`298` unresolved closure references with `--allow-missing`).

---

## 4. Live QEMU Boot Result for `prelink-22G100/kernel.macho`

Captured via `./scripts/inspect_qemu_boot.py` into `./qemu/prelink-22G100/inspect.txt`:

- **DarwinBoot handoff**: Passed `ParseKernel` and `ValidTrustCaches`, exited boot services cleanly (`DARWINBOOT: ARM64 va=0xFFFFFFF007004000 pa=0x48004000 args=0x4D190000 entry=0x493EC488 owned=0x10000000`).
- **Early XNU boot (`_msgbufp`, `5,148` bytes logged)**:
  - Reached `pmap_startup()`, `vm_page_bootstrap: 43796 free pages, 21740 wired pages`, `VM bootstrap done`
  - Initialized `IOKit IOMD setownership ENABLED`, `ATM subsystem is initialized`, `OSLog stream verification: 0`, `Firehose configured`, `BANK subsystem is initialized`
  - Completed `suspend_cluster_powerdown_locked`, registered coredump handler, reached `Initializing serial KDP`.
- **Current frontier (`_source_corecrypto14_status = 0x5`)**:
  - Passed Variant A's `image4` stop point and entered `_kernel_bootstrap_thread` -> `_kernel_startup_initialize_upto` -> `_source_corecrypto14_bootstrap` -> `com.apple.kec.corecrypto` (`corecrypto_kext_start`).
  - Trapped inside `com.apple.kec.corecrypto` with:
    - `_debugger_panic_str`: `'fileset: original component called an unmapped kernel function from %p (x0 0x%llx x1 0x%llx)'`
    - Panic frame `#8`: `0xfffffff00acd1410` (`com.apple.kec.corecrypto:__TEXT_EXEC`), immediately following `0xfffffff00acd140c: bl _unixnu_fileset_unmapped` (`0xfffffff008a5e650`).
    - Stock `22G100` instruction at `0xfffffe000acd140c` calls unmapped stock kernel symbol `0xfffffe00089adff8` (`105` call sites in `corecrypto`) with `x0 = 'corecrypto_kext_start (tracing disabled)\n'` (`kprintf` / trace helper).

---

## 5. Track A Background IPSW DMG Fetch/Decrypt Status

- Process: `task-1339` (`python3 ./scripts/fetch_ipsw_dmgs.py`)
- Log: `./ipsw/22G100/dmg-fetch.log`
- Status at report time: **RUNNING** cleanly without manual intervention.
  - `Cryptex1,SystemOS` (`043-19485-102.dmg.aea`, `1.56 GiB`): `73.5%` logged (`1176.0/1600.0 MiB` at ~1.9 MiB/s; `.partial` at `1.3 GiB`).
  - `OS` (`043-18695-102.dmg.aea`, `6.50 GiB`): queued next in `fetch_ipsw_dmgs.py`.

---

## 6. Recommended Next Focus (Phase 2A)

1. Wait for `task-1339` to finish extracting & decrypting `Cryptex1,SystemOS` and `OS` DMGs into `ipsw/22G100/`.
2. Resolve the highest-frequency unmapped kernel stubs hit by `com.apple.kec.corecrypto` (starting with `0xfffffe00089adff8` -> `_kprintf` and the remaining 11 `corecrypto` targets, plus AMFI/AppleImage4 stubs) via isolated `xnu-11417` matcher overrides / site bindings, then re-test `prelink-22G100/kernel.macho` in QEMU.
