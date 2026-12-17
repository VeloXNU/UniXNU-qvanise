#!/usr/bin/env bash
# VeloBoot non-root Android DSU virtual-disk lifecycle helper (create / status / discard).
# Creates unencrypted, GC-pinned F2FS extents in /data/gsi/ and registers /metadata/gsi/dsu/<slot>/lp_metadata
# using Android's stock VerificationActivity without root or repartitioning UFS.
set -euo pipefail

IFS=' ' read -r -a ADB_ARR <<< "${ADB:-adb}"
ACTION="${1:-status}"

usage() {
  cat <<'EOF'
Usage:
  ADB=/path/to/adb veloboot-dsu.sh status
  ADB=/path/to/adb veloboot-dsu.sh create <size_gib> [payload_mib] [dsu_slot]
  ADB=/path/to/adb veloboot-dsu.sh create-dual [userdata_gib=64] [system_gib=64] [dsu_slot=veloboot]
  ADB=/path/to/adb veloboot-dsu.sh discard

Defaults:
  size_gib    = 64          (virtual userdata_gsi size in GiB)
  payload_mib = 1           (minimal synthetic stub payload size in MiB)
  dsu_slot    = veloboot    (custom /metadata/gsi/dsu/<slot> label, matched by VeloBoot Mini-UEFI)
EOF
}

adb_sh() {
  "${ADB_ARR[@]}" shell "$@"
}

case "${ACTION}" in
  status)
    echo "=== DSU Status ==="
    adb_sh "gsi_tool status"
    echo "=== /data Usage ==="
    adb_sh "df -h /data"
    ;;

  create)
    GIB="${2:-64}"
    PAYLOAD_MIB="${3:-1}"
    SLOT="${4:-veloboot}"
    if ! [[ "${GIB}" =~ ^[0-9]+$ ]] || [ "${GIB}" -lt 8 ]; then
      echo "ERROR: size_gib must be an integer >= 8 (got '${GIB}')" >&2
      exit 2
    fi
    UD_BYTES=$((GIB * 1024 * 1024 * 1024))
    IMG_BYTES=$((PAYLOAD_MIB * 1024 * 1024))

    echo "[veloboot-dsu] Creating minimal ${PAYLOAD_MIB} MiB sparse gzip stub in /sdcard/Download/velo_stub.gz..."
    adb_sh "dd if=/dev/zero of=/sdcard/Download/velo_stub bs=1048576 count=${PAYLOAD_MIB} 2>/dev/null && gzip -f /sdcard/Download/velo_stub"

    echo "[veloboot-dsu] Launching non-root VerificationActivity (slot=${SLOT}, userdata=${GIB} GiB, auto-enable=false)..."
    adb_sh "am start-activity --user 0 -n com.android.dynsystem/.VerificationActivity \
      -a android.os.image.action.START_INSTALL \
      -d file:///sdcard/Download/velo_stub.gz \
      --el KEY_SYSTEM_SIZE ${IMG_BYTES} \
      --el KEY_USERDATA_SIZE ${UD_BYTES} \
      --es KEY_DSU_SLOT ${SLOT} \
      --ez KEY_ENABLE_WHEN_COMPLETED false"

    echo "[veloboot-dsu] Waiting for gsi_tool installed state..."
    for _ in $(seq 1 60); do
      st="$(adb_sh "gsi_tool status" | tr '\r' ' ' | xargs)"
      if [[ "${st}" == *installed* ]]; then
        echo "[veloboot-dsu] Ready: ${st}"
        adb_sh "rm -f /sdcard/Download/velo_stub.gz; df -h /data"
        exit 0
      fi
      sleep 2
    done
    echo "ERROR: Timed out waiting for DSU installation to reach 'installed' state" >&2
    exit 1
    ;;

  create-dual)
    UD_GIB="${2:-64}"
    SYS_GIB="${3:-64}"
    SLOT="${4:-veloboot}"
    UD_BYTES=$((UD_GIB * 1024 * 1024 * 1024))
    SYS_BYTES=$((SYS_GIB * 1024 * 1024 * 1024))
    SYS_BLKS=$((SYS_GIB * 262144))
    TMP_SPARSE="/tmp/velo_sparse_${SYS_GIB}g.img.gz"
    python3 -c "
import gzip, struct
hdr = struct.pack('<IHHHHIIII', 0xed26ff3a, 1, 0, 28, 12, 4096, ${SYS_BLKS}, 1, 0)
chk = struct.pack('<HHII', 0xCAC3, 0, ${SYS_BLKS}, 12)
open('${TMP_SPARSE}', 'wb').write(gzip.compress(hdr + chk))
"
    "${ADB_ARR[@]}" push "${TMP_SPARSE}" /sdcard/Download/velo_sparse_sys.img.gz
    rm -f "${TMP_SPARSE}"
    echo "[veloboot-dsu] Launching non-root VerificationActivity (slot=${SLOT}, userdata_gsi=${UD_GIB} GiB, system_gsi=${SYS_GIB} GiB)..."
    adb_sh "am start-activity --user 0 -n com.android.dynsystem/.VerificationActivity \
      -a android.os.image.action.START_INSTALL \
      -d file:///sdcard/Download/velo_sparse_sys.img.gz \
      --el KEY_SYSTEM_SIZE ${SYS_BYTES} \
      --el KEY_USERDATA_SIZE ${UD_BYTES} \
      --es KEY_DSU_SLOT ${SLOT} \
      --ez KEY_ENABLE_WHEN_COMPLETED false"
    echo "[veloboot-dsu] Waiting for gsi_tool installed state..."
    for _ in $(seq 1 180); do
      st="$(adb_sh "gsi_tool status" | tr '\r' ' ' | xargs)"
      if [[ "${st}" == *installed* ]]; then
        echo "[veloboot-dsu] Dual 64G partitions ready: ${st}"
        adb_sh "rm -f /sdcard/Download/velo_sparse_sys.img.gz; df -h /data"
        exit 0
      fi
      sleep 2
    done
    echo "ERROR: Timed out waiting for dual DSU install" >&2
    exit 1
    ;;

  discard)
    echo "[veloboot-dsu] Discarding DSU installation (keeping Stock Android intact)..."
    adb_sh "am start-service --user 0 -n com.android.dynsystem/.DynamicSystemInstallationService \
      -a com.android.dynsystem.ACTION_DISCARD_INSTALL || true"
    sleep 2
    adb_sh "gsi_tool status; df -h /data"
    ;;

  -h|--help|help)
    usage
    ;;

  *)
    usage >&2
    exit 2
    ;;
esac
