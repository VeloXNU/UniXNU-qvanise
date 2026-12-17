#!/usr/bin/env bash
# Rebuild the dedicated iPadOS 18 rev46 plugin. Never boot a device here.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
host=jlw@m3-max.local
macdir=/Volumes/data/nt01-ipados18/hw/m2a-ios18-rev46
out=${1:?provide a new output directory}
mkdir "$out"
out=$(realpath "$out")
cd "$out"
mkdir -p src/plugin src/hw/a7xx
for name in plugin/M2ACommandQueue.m plugin/M2APlugin.h plugin/M2AResources.m hw/a7xx/a7xx_pipeline.c hw/a7xx/a7xx_pipeline.h; do
  git -C "$root/../metal2adreno" show "27042b68ee6357b8a61d763306ebd05c7eeafcd4:src/$name" > "src/$name"
done
git apply --whitespace=error "$root/patches/m2a-27042b6-shell-linear.patch"
for name in plugin/M2ACommandQueue.m plugin/M2APlugin.h plugin/M2AResources.m hw/a7xx/a7xx_pipeline.c hw/a7xx/a7xx_pipeline.h; do
  ssh -o BatchMode=yes "$host" "cat $macdir/src/$name" | cmp - "src/$name" || {
    echo "Mac source differs. Review local changes before rebuilding." >&2
    exit 1
  }
done
ssh -o BatchMode=yes "$host" "cd $macdir/build-ios18-abi && /Applications/CLion.app/Contents/bin/ninja/mac/aarch64/ninja Metal2Adreno && codesign -f -s - --timestamp=none src/plugin/Metal2Adreno.bundle && codesign --verify --strict src/plugin/Metal2Adreno.bundle"
scp -qr "$host:$macdir/build-ios18-abi/src/plugin/Metal2Adreno.bundle" .
python3 - "$root" <<'PY'
import sys,pathlib
sys.path.insert(0,str(pathlib.Path(sys.argv[1])/"scripts"))
import pack_m2a_addon_22G100 as p
p.BUNDLE_DIR=pathlib.Path.cwd()/p.BUNDLE_DIR.name
p.OUT_ADDON=pathlib.Path.cwd()/p.OUT_ADDON.name
p.OUT_TRUST=pathlib.Path.cwd()/p.OUT_TRUST.name
p.main()
PY
sha256sum Metal2Adreno.bundle/Metal2Adreno gpuaddon-22G100.bin trustcache-22G100-m2a.bundle
