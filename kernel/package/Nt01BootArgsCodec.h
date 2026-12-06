#ifndef NT01_BOOTARGS_CODEC_H_
#define NT01_BOOTARGS_CODEC_H_

#include <stddef.h>
#include <stdint.h>

#ifdef NT01_XNU_KERNEL
#include <libkern/section_keywords.h>
#define NT01_BOOTARGS_TEXT MARK_AS_FIXUP_TEXT
#else
#define NT01_BOOTARGS_TEXT
#endif

#define NT01_BOOTARGS_MAX_EXPANDED 4096u
#define NT01_BOOTARGS_MAX_WIRE     1024u

#define NT01_BOOTARGS_B85_ALPHABET \
  "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+^!/*?&<>()[]{}@%$~_"

/*
 * Immutable v1 preset dictionary shared byte-for-byte with kit/bootargs_codec.py.
 * Never mutate existing v1 bytes after release; introduce zba2: for any new dictionary.
 */
#define NT01_BOOTARGS_DICT_V1 \
  "debug=0x14e uefi-watchdog=1 autoreset=180 pmgr=2 allow-root-hash-mismatch=1 " \
  "use_contiguous_hint=0 kt_fixed_zones=120 -no_slto_panic smp=1 vsync=144 " \
  "offline-legacy-unit-scale=2 gpu-addon=1 armcpu-spi-ipi=1 armcpu-self-ipi=1 " \
  "timebase-hz=24000000 native-source-storage=1 native-ufs-root=1 storage-probe=1 " \
  "vc-text=0 qcom-usb-debug=1 qcom-usb-ctl=1 -enable_kprintf_spam log=0 " \
  "data-persist=0 data-reset=0 sheng-video=0 offline-mobile-graphics-load=1 " \
  "offline-legacy-register=1 offline-legacy-phase=4 offline-legacy-gop=1 " \
  "offline-legacy-pm=1 offline-legacy-validate=1 offline-legacy-transfer=1 " \
  "offline-legacy-retire=1 io=0x8 armcpu-edge=1 nt01-gmu-start=1 vsync-fixed=1 " \
  "fb-gpu=1 offline-key-events=1 aks=1 aks-sls=3 kern.maxvnodes=65536 " \
  "native-ufs-spin-us=1000 no-lc=1 lite=1 fb-bgra=1 offline-mobile-graphics-client=1 " \
  "wallpaper-freeze=1 native-ufs-wait=1 battery=1 adsp=3 charge-auth=0 log-power=1 " \
  "usb-sdp-ma=900 nt01-gx-lvl=12 cpufreq=3 dpu-scanout=2 nt01-gpu-llcc=1 tum=d " \
  "touch=4 gpu-purge=0 metal-flow=6 nt01-wifi=1 audio=5 " \
  "nt01-wifi- nt01-bt- nt01-sensor- nt01-audio- nt01-dpu- nt01-touch- " \
  "nt01-gpu- nt01-pmgr- nt01-usb- nt01-batt- ca-triple-buffer=1 " \
  "disable-jobs=com.apple. enable-jobs=com.apple."

#define NT01_ZBA_PLAIN           0
#define NT01_ZBA_EXPANDED        1
#define NT01_ZBA_ERR_ARG        -1
#define NT01_ZBA_ERR_B85        -2
#define NT01_ZBA_ERR_HEADER     -3
#define NT01_ZBA_ERR_DEFLATE    -4
#define NT01_ZBA_ERR_CRC        -5
#define NT01_ZBA_ERR_ASCII      -6
#define NT01_ZBA_ERR_OVERFLOW   -7

NT01_BOOTARGS_TEXT uint16_t
nt01_bootargs_crc16(const uint8_t *data, size_t len);

NT01_BOOTARGS_TEXT int
nt01_bootargs_b85_decode(
  const char *src,
  size_t     src_len,
  uint8_t    *dst,
  size_t     dst_cap,
  size_t     *dst_len);

NT01_BOOTARGS_TEXT int
nt01_bootargs_inflate_raw(
  const uint8_t *src,
  size_t        src_len,
  const uint8_t *dict,
  size_t        dict_len,
  uint8_t       *dst,
  size_t        dst_cap,
  size_t        *dst_len);

NT01_BOOTARGS_TEXT int
nt01_bootargs_expand(
  const char *in,
  char       *out,
  size_t     out_cap,
  size_t     *out_len);

#ifndef NT01_XNU_KERNEL
int
nt01_bootargs_b85_encode(
  const uint8_t *src,
  size_t        src_len,
  char          *dst,
  size_t        dst_cap,
  size_t        *dst_len);
#endif

#endif /* NT01_BOOTARGS_CODEC_H_ */
