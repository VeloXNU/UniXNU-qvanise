#!/usr/bin/env bash
set -euo pipefail

ROOT=${NT01_IPADOS18_MAC_ROOT:-/Volumes/data/nt01-ipados18}
cd "$ROOT"

JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
export UNIXNU_XNU_ARCH=arm64e
export UNIXNU_IOS_VERSION=18.0
export UNIXNU_LIBPTHREAD_COMMIT=1ebf56b3a702df53213c2996e5e128a535d2577e
XNU_DARWIN=24.6.0
XNU_VERSION=11417.140.69
XNU_TARGET_DEFINE=-DXNU_TARGET_OS_IOS

export KERNEL_SDKROOT="$ROOT/.cache/fakeroot"
export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/lld/bin:$PATH"

OBJ_DIR="$ROOT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
test -f "$OBJ_DIR/link.filelist"

PY=python3
if [ -x /opt/homebrew/bin/python3.12 ]; then PY=/opt/homebrew/bin/python3.12; fi

echo "=== [1/4] Build corecrypto-2023 (plain + namespaced) ==="
if [ ! -f "$ROOT/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a" ]; then
  "$PY" "$ROOT/scripts/build-corecrypto-14.py"
  "$PY" "$ROOT/scripts/build-corecrypto-14.py" --namespace
fi

echo "=== [2/4] Build libpthread_kernel.a ==="
if [ ! -f "$ROOT/build/libpthread-kernel/libpthread_kernel.a" ]; then
  "$PY" "$ROOT/scripts/build-libpthread-kernel.py"
fi

echo "=== [3/4] Build ArmVirtPlatform, ArmDTPlatform, ArmCpu ==="
"$PY" "$ROOT/scripts/build-arm-driver.py" ArmVirtPlatform
"$PY" "$ROOT/scripts/build-arm-driver.py" ArmDTPlatform
"$PY" "$ROOT/scripts/build-arm-driver.py" ArmCpu

# Ensure classic-linker xcrun shim exists for Variant A (XNU_KERNEL_CHAINED_FIXUPS=0)
mkdir -p "$ROOT/.cache/bin"
CLASSIC_LD="${CLASSIC_LD:-/Volumes/data/nt01-kit/lanes/ipados-2721-audit/mac/build-inputs/tools/classic-linker/bin/arm64-apple-darwin20.0.0-ld}"
if [ -x "$CLASSIC_LD" ]; then
  cat > "$ROOT/.cache/bin/ld-classic" <<SH
#!/bin/sh
exec "$CLASSIC_LD" "\$@"
SH
  chmod +x "$ROOT/.cache/bin/ld-classic"
  cat > "$ROOT/.cache/bin/xcrun" <<'SH'
#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
if args and args[-1] == "ld-classic" and any(a in ("-find", "--find", "-f") for a in args):
    print(os.path.join(os.path.dirname(os.path.abspath(__file__)), "ld-classic"))
    sys.exit(0)
os.execv("/usr/bin/xcrun", ["/usr/bin/xcrun"] + args)
SH
  chmod +x "$ROOT/.cache/bin/xcrun"
fi

OWNER_DATA_HEADER="$ROOT/build/xnu/owner-data-volume.h"
cat > "$OWNER_DATA_HEADER" <<'HDR'
/* Scratch Data IOKit selection disabled. */
#define XNU_OWNER_CACHE_VOLUME_UUID "8846FE78-2910-4297-AF97-D59BB6F8FC16"
HDR

VM_UNIX_TYPES=
if grep -q FORCE_UNSAFE_TYPES .cache/xnu-work/bsd/conf/Makefile.template; then
  VM_UNIX_TYPES=-DVM_UNSAFE_TYPES
fi

# Clean prior non-CORECRYPTO14/non-PAN build once using a stamp so all objects recompile with CORECRYPTO14=1 & NATIVE_PAN=1
STAMP="$OBJ_DIR/.qemu-variant-flags"
WANT_STAMP="corecrypto14=1:pan=1:arch=arm64e:ios=18.0"
if [ "$(cat "$STAMP" 2>/dev/null || true)" != "$WANT_STAMP" ]; then
  echo "=== [clean] Rebuilding XNU objects with XNU_SOURCE_CORECRYPTO14=1 and XNU_NATIVE_PAN=1 ==="
  rm -rf "$ROOT/build/xnu/ios-obj" "$ROOT/build/xnu/ios-sym" "$ROOT/build/xnu/ios-dst"
fi

EXTRA_CFLAGS="-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 -DXNU_SOURCE_CORECRYPTO14=1 -DXNU_BOOT_PROGRESS=0"

CRYPTO_ARCHIVE="$ROOT/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a"
ARMVIRT_ARCHIVE="$ROOT/build/armvirt-platform/libArmVirtPlatform.a"
ARMCPU_ARCHIVE="$ROOT/build/armcpu/libArmCpu.a"
PTHREAD_ARCHIVE="$ROOT/build/libpthread-kernel/libpthread_kernel.a"
for f in "$CRYPTO_ARCHIVE" "$ARMVIRT_ARCHIVE" "$ARMCPU_ARCHIVE" "$PTHREAD_ARCHIVE"; do
  test -f "$f"
done

KERNEL_EXTRA_ARCHIVES="-L$KERNEL_SDKROOT/usr/local/lib/kernel -lfirehose_kernel $CRYPTO_ARCHIVE -Wl,-force_load,$ARMVIRT_ARCHIVE -Wl,-force_load,$ARMCPU_ARCHIVE -Wl,-force_load,$PTHREAD_ARCHIVE"
KERNEL_ARCHIVE_DEPENDENCIES="$CRYPTO_ARCHIVE $ARMVIRT_ARCHIVE $ARMCPU_ARCHIVE $PTHREAD_ARCHIVE"

build_variant() {
  local mode="$1" chained="$2" prng_flag="$3" outdir="$4"
  echo "=== [4/4] Building XNU variant: $mode (chained=$chained) ==="
  # Invalidate mode-dependent objects
  rm -f "$OBJ_DIR/osfmk/DEVELOPMENT/prng_random.o" \
        "$OBJ_DIR/osfmk/DEVELOPMENT/startup.o" \
        "$OBJ_DIR/osfmk/DEVELOPMENT/start.o" \
        "$OBJ_DIR/iokit/DEVELOPMENT/KernelConfigTables.cpo" \
        "$OBJ_DIR/mach.development.bcm2837" \
        "$OBJ_DIR/mach.development.bcm2837.unstripped" \
        "$OBJ_DIR/mach.development.bcm2837.unstripped.noctf"

  make -C .cache/xnu-work build \
    "XCRUN=$ROOT/.cache/bin/xcrun" \
    SDKROOT=iphoneos ARCH_CONFIGS=ARM64 MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
    ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG="$UNIXNU_XNU_ARCH" \
    LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
    ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
    DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=$UNIXNU_IOS_VERSION $XNU_TARGET_DEFINE" \
    DEPLOYMENT_LINKER_FLAGS="-Wl,-ios_version_min,$UNIXNU_IOS_VERSION" \
    RC_DARWIN_KERNEL_VERSION="$XNU_DARWIN" RC_ProjectSourceVersion="$XNU_VERSION" \
    BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j"$JOBS" \
    CFLAGS_EXTRA="$EXTRA_CFLAGS" \
    XNU_KERNEL_CHAINED_FIXUPS="$chained" \
    "KernelConfigTables.cpo_CFLAGS_ADD=" \
    "prng_random.o_CFLAGS_ADD=$prng_flag" \
    "startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=1" \
    "vfs_conf.o_CFLAGS_ADD=-DMOCKFS=0" \
    "ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE=0" \
    "bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR=0 -DXNU_VERIFIED_ROOT_PROBE=0 -DXNU_OWNER_ROOT_AUDIT=0 -DXNU_OWNER_ROOT_TRUST=0 -DXNU_ADRENO_FIRMWARE_PROBE=0 -DXNU_ADRENO_PM4_PROBE=0 -DXNU_SMMU4K_PROBE=0 -DXNU_CONSTANT_UPLOADS_PROBE=0 -DXNU_NATIVE_LEGACY_DISPLAY=0 -DXNU_NATIVE_OFFLINE_GPU=0" \
    "IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY=0 -DXNU_NATIVE_LEGACY_DISPLAY=0" \
    "IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST=0" \
    "kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT=0 -DXNU_OWNER_CACHE_MOUNT=0 -DXNU_OWNER_CACHE_STARTUP=0 -DXNU_OWNER_BOOT_MANIFEST=0 -DXNU_OWNER_DATA_MOUNT=0 -DXNU_NATIVE_RAM_BLOCK=0 -DXNU_OWNER_CRYPTEX_FILES=0 -DXNU_OWNER_UNION_SYSTEMOS=0 -include $OWNER_DATA_HEADER" \
    "vm_unix.o_CFLAGS_ADD=$VM_UNIX_TYPES -DXNU_OWNER_CACHE_CARRIER=0 -DXNU_OWNER_CACHE_CARRIER_WRONG_UUID=0" \
    "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=0" \
    "zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE=0" \
    "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1" \
    "copyio.o_CFLAGS_ADD=-march=armv8.1-a" \
    "pcb.o_CFLAGS_ADD=-march=armv8.1-a" \
    "platform_tests.o_CFLAGS_ADD=-march=armv8.1-a" \
    "LD_KERNEL_ARCHIVES=$KERNEL_EXTRA_ARCHIVES" \
    "XNU_EXTERNAL_KERNEL_ARCHIVES=$KERNEL_ARCHIVE_DEPENDENCIES" \
    OBJROOT="$ROOT/build/xnu/ios-obj" \
    SYMROOT="$ROOT/build/xnu/ios-sym" \
    DSTROOT="$ROOT/build/xnu/ios-dst"

  mkdir -p "$ROOT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
  printf '%s\n' "$WANT_STAMP" > "$STAMP"
  mkdir -p "$outdir"
  cp "$OBJ_DIR/mach.development.bcm2837.unstripped" "$outdir/mach.development.bcm2837.unstripped"
  cp "$OBJ_DIR/mach.development.bcm2837.unstripped.noctf" "$outdir/mach.development.bcm2837.unstripped.noctf"
}

if [ ! -f "$ROOT/build/qemu-standalone/mach.development.bcm2837.unstripped" ] || [ "${FORCE_VARIANT_A:-0}" = 1 ]; then
  build_variant "standalone-qemu" 0 "" "$ROOT/build/qemu-standalone"
  "$PY" "$ROOT/scripts/seal_source_crypto_11417.py" "$ROOT/build/qemu-standalone/mach.development.bcm2837.unstripped"
fi
build_variant "fileset-prelink-input" 1 "" "$ROOT/build/qemu-fileset-input"

echo "=== Artifacts ==="
ls -lh "$ROOT/build/qemu-standalone/mach.development.bcm2837.unstripped" "$ROOT/build/qemu-fileset-input/mach.development.bcm2837.unstripped.noctf"
shasum -a 256 "$ROOT/build/qemu-standalone/mach.development.bcm2837.unstripped" "$ROOT/build/qemu-fileset-input/mach.development.bcm2837.unstripped.noctf"
