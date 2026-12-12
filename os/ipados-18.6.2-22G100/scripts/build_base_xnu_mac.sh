#!/usr/bin/env bash
set -euo pipefail

ROOT=${NT01_IPADOS18_MAC_ROOT:-/Volumes/data/nt01-ipados18}
cd "$ROOT"

JOBS=${JOBS:-$(sysctl -n hw.ncpu)}
XNU_DARWIN=${UNIXNU_XNU_DARWIN:-24.6.0}
XNU_VERSION=${UNIXNU_XNU_VERSION:-11417.140.69}
XNU_ARCH_STRING=${UNIXNU_XNU_ARCH:-arm64e}
IOS_VERSION=${UNIXNU_IOS_VERSION:-18.0}
XNU_TARGET_DEFINE=-DXNU_TARGET_OS_IOS

CMAKE=${CMAKE:-/Volumes/data/nt01-kit/lanes/usb-screenshot/mac/build-inputs/tools/venv/lib/python3.12/site-packages/cmake/data/bin/cmake}
NINJA=${NINJA:-/Volumes/data/nt01-kit/lanes/usb-screenshot/mac/build-inputs/tools/venv/bin/ninja}
if [ ! -x "$CMAKE" ]; then CMAKE=$(command -v cmake); fi
if [ ! -x "$NINJA" ]; then NINJA=$(command -v ninja); fi

export KERNEL_SDKROOT="$ROOT/.cache/fakeroot"
mkdir -p "$KERNEL_SDKROOT/usr/local/include/kernel" "$ROOT/build/xnu/obj/EXPORT_HDRS/libsa"

echo "=== [Stage A] Build AvailabilityVersions ==="
if [ ! -x "$KERNEL_SDKROOT/usr/local/libexec/availability.pl" ]; then
  make -C refer/AvailabilityVersions install -j"$JOBS" \
    OBJROOT="$ROOT/build/availability" SYMROOT="$ROOT/build/availability" \
    DSTROOT="$KERNEL_SDKROOT" CMAKE="$CMAKE" NINJA="$NINJA"
fi
export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
test -x "$XNU_AVAILABILITY_PL"

echo "=== [Stage B] Restore TrustCache headers & stage libplatform/libdispatch ==="
UNIXNU_DRIVERKIT_TAG="${UNIXNU_DRIVERKIT_TAG:-xnu-10063.121.3}" \
UNIXNU_TRUSTCACHE_TAG="${UNIXNU_TRUSTCACHE_TAG:-xnu-8796.101.5}" \
  python3 scripts/prepare-xnu-source.py

copy_tree() {
  mkdir -p "$2"
  cp -R "$1/." "$2/"
}
copy_tree refer/libplatform/include "$KERNEL_SDKROOT/usr/local/include"
copy_tree refer/libplatform/private "$KERNEL_SDKROOT/usr/local/include"
copy_tree refer/libplatform/private/platform \
  "$KERNEL_SDKROOT/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"

python3 - <<'PY'
from pathlib import Path
import subprocess
output = Path('.cache/fakeroot/usr/local/include/os')
output.mkdir(parents=True, exist_ok=True)
for header in Path('refer/libdispatch/os').glob('*.h'):
    result = subprocess.run(['unifdef', '-DKERNEL=1', '-DOS_FIREHOSE_SPI=1',
                             '-DOS_VOUCHER_ACTIVITY_SPI_TYPES=1',
                             '-UOS_VOUCHER_ACTIVITY_SPI', str(header)], capture_output=True)
    if result.returncode not in (0, 1):
        raise SystemExit(result.stderr.decode())
    target = output / header.name
    if not target.exists() or target.read_bytes() != result.stdout:
        target.write_bytes(result.stdout)
PY

echo "=== [Stage C] installhdrs & build libfirehose_kernel.a ($XNU_ARCH_STRING, iOS $IOS_VERSION) ==="
if [ ! -f "$KERNEL_SDKROOT/.xnu-$XNU_VERSION-headers" ]; then
  make -C .cache/xnu-work installhdrs SDKROOT=macosx ARCH_CONFIGS=ARM64 \
    MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
    RC_DARWIN_KERNEL_VERSION="$XNU_DARWIN" RC_ProjectSourceVersion="$XNU_VERSION" \
    MAKEJOBS=-j"$JOBS" OBJROOT="$ROOT/build/xnu/obj" \
    SYMROOT="$ROOT/build/xnu/sym" DSTROOT="$KERNEL_SDKROOT"
  touch "$KERNEL_SDKROOT/.xnu-$XNU_VERSION-headers"
fi

if [ ! -f "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a" ]; then
  rm -rf .cache/libdispatch-work
  mkdir -p .cache
  cp -R refer/libdispatch .cache/libdispatch-work
  python3 - <<'PY'
from pathlib import Path
p = Path('.cache/libdispatch-work/xcodeconfig/libfirehose_kernel.xcconfig')
s = p.read_text()
s = s.replace('$(SDKROOT)/System/Library/Frameworks/Kernel.framework',
              '$(FAKEROOT_DIR)/System/Library/Frameworks/Kernel.framework')
s = s.replace('$(SDKROOT)/usr/local/include', '$(FAKEROOT_DIR)/usr/local/include')
lines = s.splitlines()
for index, line in enumerate(lines):
    if line.startswith('HEADER_SEARCH_PATHS =') and '$(SDKROOT)/usr/include' not in line:
        lines[index] += (' $(SDKROOT)/usr/include $(FAKEROOT_DIR)/usr/local/include'
                         ' $(PROJECT_DIR)/../xnu-work/EXTERNAL_HEADERS')
s = '\n'.join(lines) + '\n'
p.write_text(s)
PY
  xcodebuild install -project .cache/libdispatch-work/libdispatch.xcodeproj \
    -target libfirehose_kernel -configuration Release -sdk iphoneos -jobs "$JOBS" \
    ARCHS="$XNU_ARCH_STRING" VALID_ARCHS="$XNU_ARCH_STRING" ONLY_ACTIVE_ARCH=NO \
    IPHONEOS_DEPLOYMENT_TARGET="$IOS_VERSION" \
    CODE_SIGNING_ALLOWED=NO GCC_TREAT_WARNINGS_AS_ERRORS=NO \
    OBJROOT="$ROOT/build/firehose/obj" SYMROOT="$ROOT/build/firehose/sym" \
    DSTROOT="$KERNEL_SDKROOT" FAKEROOT_DIR="$KERNEL_SDKROOT"
  if [ -f "$KERNEL_SDKROOT/usr/local/lib/kernel/liblibfirehose_kernel.a" ]; then
    cp "$KERNEL_SDKROOT/usr/local/lib/kernel/liblibfirehose_kernel.a" \
       "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a"
  fi
fi
xcrun lipo -info "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a"

echo "=== [Stage D] Build Base XNU $XNU_VERSION (DEVELOPMENT_ARM64_BCM2837, $XNU_ARCH_STRING) ==="
OWNER_DATA_HEADER="$ROOT/build/xnu/owner-data-volume.h"
mkdir -p "$ROOT/build/xnu"
cat > "$OWNER_DATA_HEADER" <<'HDR'
/* Scratch Data IOKit selection disabled. */
#define XNU_OWNER_CACHE_VOLUME_UUID "8846FE78-2910-4297-AF97-D59BB6F8FC16"
HDR

VM_UNIX_TYPES=
if grep -q FORCE_UNSAFE_TYPES .cache/xnu-work/bsd/conf/Makefile.template; then
  VM_UNIX_TYPES=-DVM_UNSAFE_TYPES
fi

EXTRA_CFLAGS="-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=0 -DXNU_BOOT_PROGRESS=0"

mkdir -p "$ROOT/.cache/bin"
EXTRA_XCRUN_ARGS=()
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
  export PATH="$ROOT/.cache/bin:$PATH"
  EXTRA_XCRUN_ARGS=("XCRUN=$ROOT/.cache/bin/xcrun")
fi

make -C .cache/xnu-work build \
  ${EXTRA_XCRUN_ARGS[@]+"${EXTRA_XCRUN_ARGS[@]}"} \
  SDKROOT=iphoneos ARCH_CONFIGS=ARM64 MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=DEVELOPMENT \
  ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG="$XNU_ARCH_STRING" \
  LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
  ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
  DEPLOYMENT_TARGET_FLAGS="-miphoneos-version-min=$IOS_VERSION $XNU_TARGET_DEFINE" \
  DEPLOYMENT_LINKER_FLAGS="-Wl,-ios_version_min,$IOS_VERSION" \
  RC_DARWIN_KERNEL_VERSION="$XNU_DARWIN" RC_ProjectSourceVersion="$XNU_VERSION" \
  BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 MAKEJOBS=-j"$JOBS" \
  CFLAGS_EXTRA="$EXTRA_CFLAGS" \
  XNU_KERNEL_CHAINED_FIXUPS=0 \
  "KernelConfigTables.cpo_CFLAGS_ADD=" \
  "prng_random.o_CFLAGS_ADD=" \
  "startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=0" \
  "vfs_conf.o_CFLAGS_ADD=-DMOCKFS=0" \
  "ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE=0" \
  "bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR=0 -DXNU_VERIFIED_ROOT_PROBE=0 -DXNU_OWNER_ROOT_AUDIT=0 -DXNU_OWNER_ROOT_TRUST=0 -DXNU_ADRENO_FIRMWARE_PROBE=0 -DXNU_ADRENO_PM4_PROBE=0 -DXNU_SMMU4K_PROBE=0 -DXNU_CONSTANT_UPLOADS_PROBE=0 -DXNU_NATIVE_LEGACY_DISPLAY=0 -DXNU_NATIVE_OFFLINE_GPU=0" \
  "IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY=0 -DXNU_NATIVE_LEGACY_DISPLAY=0" \
  "IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST=0" \
  "kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT=0 -DXNU_OWNER_CACHE_MOUNT=0 -DXNU_OWNER_CACHE_STARTUP=0 -DXNU_OWNER_BOOT_MANIFEST=0 -DXNU_OWNER_DATA_MOUNT=0 -DXNU_NATIVE_RAM_BLOCK=0 -DXNU_OWNER_CRYPTEX_FILES=0 -DXNU_OWNER_UNION_SYSTEMOS=0 -include $OWNER_DATA_HEADER" \
  "vm_unix.o_CFLAGS_ADD=$VM_UNIX_TYPES -DXNU_OWNER_CACHE_CARRIER=0 -DXNU_OWNER_CACHE_CARRIER_WRONG_UUID=0" \
  "pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=0" \
  "zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE=0" \
  "start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=0" \
  "copyio.o_CFLAGS_ADD=" \
  "pcb.o_CFLAGS_ADD=" \
  "platform_tests.o_CFLAGS_ADD=" \
  OBJROOT="$ROOT/build/xnu/ios-obj" \
  SYMROOT="$ROOT/build/xnu/ios-sym" \
  DSTROOT="$ROOT/build/xnu/ios-dst"

KERNEL="$ROOT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped"
ls -lh "$KERNEL"
file "$KERNEL"
size "$KERNEL"
strings "$KERNEL" | grep -m 3 "Darwin Kernel Version" || true
shasum -a 256 "$KERNEL"
