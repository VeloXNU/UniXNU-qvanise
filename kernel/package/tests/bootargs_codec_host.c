/* Host ASan/UBSan test suite & CLI decode helper for Nt01BootArgsCodec. */
#include "../Nt01BootArgsCodec.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static size_t
zlib_raw_compress(
  const uint8_t *in,
  size_t        in_len,
  const uint8_t *dict,
  size_t        dict_len,
  int           level,
  int           strategy,
  uint8_t       *out,
  size_t        out_cap)
{
  z_stream zs;
  int      rc;
  size_t   written;

  memset(&zs, 0, sizeof(zs));
  rc = deflateInit2(&zs, level, Z_DEFLATED, -15, 8, strategy);
  assert(rc == Z_OK);
  if (dict != NULL && dict_len > 0u) {
    rc = deflateSetDictionary(&zs, dict, (uInt)dict_len);
    assert(rc == Z_OK);
  }
  zs.next_in = (Bytef *)(uintptr_t)in;
  zs.avail_in = (uInt)in_len;
  zs.next_out = out;
  zs.avail_out = (uInt)out_cap;
  rc = deflate(&zs, Z_FINISH);
  assert(rc == Z_STREAM_END);
  written = zs.total_out;
  deflateEnd(&zs);
  return written;
}

static void
build_zba_token(
  const char *plain,
  int        use_dict,
  int        level,
  int        strategy,
  char       *tok_out,
  size_t     tok_cap)
{
  static const char dict_v1[] = NT01_BOOTARGS_DICT_V1;
  uint8_t  pkt[2048];
  size_t   plain_len = strlen(plain);
  uint16_t crc = nt01_bootargs_crc16((const uint8_t *)plain, plain_len);
  size_t   comp_len;
  size_t   b85_len = 0;
  int      rc;

  assert(plain_len > 0u && plain_len < NT01_BOOTARGS_MAX_EXPANDED);
  pkt[0] = (uint8_t)(plain_len & 0xffu);
  pkt[1] = (uint8_t)((plain_len >> 8) & 0xffu);
  pkt[2] = (uint8_t)(crc & 0xffu);
  pkt[3] = (uint8_t)((crc >> 8) & 0xffu);
  comp_len = zlib_raw_compress(
    (const uint8_t *)plain,
    plain_len,
    use_dict ? (const uint8_t *)dict_v1 : NULL,
    use_dict ? (sizeof(dict_v1) - 1u) : 0u,
    level,
    strategy,
    pkt + 4,
    sizeof(pkt) - 4u);

  assert(tok_cap > 6u);
  tok_out[0] = 'z';
  tok_out[1] = 'b';
  tok_out[2] = 'a';
  tok_out[3] = use_dict ? '1' : '0';
  tok_out[4] = ':';
  rc = nt01_bootargs_b85_encode(pkt, 4u + comp_len, tok_out + 5, tok_cap - 5u, &b85_len);
  assert(rc == 0);
  assert(5u + b85_len < tok_cap);
  tok_out[5u + b85_len] = '\0';
}

static void
test_b85_roundtrip_and_errors(void)
{
  const uint8_t samples[][8] = {
    {0x00, 0x00, 0x00, 0x00},
    {0xff, 0xff, 0xff, 0xff},
    {0xde, 0xad, 0xbe, 0xef, 0xca, 0xfe},
    {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef},
  };
  const size_t lens[] = {1, 2, 3, 4, 5, 6, 7, 8};
  char    enc[64];
  uint8_t dec[64];
  size_t  enc_len = 0;
  size_t  dec_len = 0;
  size_t  i;

  assert(nt01_bootargs_b85_encode((const uint8_t *)"", 0, enc, sizeof(enc), &enc_len) == 0);
  assert(enc_len == 0);
  assert(nt01_bootargs_b85_decode("", 0, dec, sizeof(dec), &dec_len) == 0);
  assert(dec_len == 0);

  for (i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
    size_t l = lens[i];
    const uint8_t *src = samples[i % 4];
    assert(nt01_bootargs_b85_encode(src, l, enc, sizeof(enc), &enc_len) == 0);
    assert(nt01_bootargs_b85_decode(enc, enc_len, dec, sizeof(dec), &dec_len) == 0);
    assert(dec_len == l);
    assert(memcmp(dec, src, l) == 0);
  }

  /* Reject len % 5 == 1 */
  assert(nt01_bootargs_b85_decode("0", 1, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);
  assert(nt01_bootargs_b85_decode("012345", 6, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);

  /* Reject invalid characters (quotes, spaces, backslash, =) */
  assert(nt01_bootargs_b85_decode("\"1234", 5, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);
  assert(nt01_bootargs_b85_decode("0=234", 5, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);
  assert(nt01_bootargs_b85_decode("0 234", 5, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);

  /* Reject 32-bit overflow ("_____", 85^5 - 1 > 2^32 - 1) */
  assert(nt01_bootargs_b85_decode("_____", 5, dec, sizeof(dec), &dec_len) == NT01_ZBA_ERR_B85);
}

static void
test_inflate_modes_and_roundtrips(void)
{
  const char *desktop_common =
    "debug=0x14e uefi-watchdog=1 autoreset=180 pmgr=2 allow-root-hash-mismatch=1 "
    "use_contiguous_hint=0 kt_fixed_zones=120 -no_slto_panic smp=1 vsync=144 "
    "offline-legacy-unit-scale=2 gpu-addon=1 armcpu-spi-ipi=1 armcpu-self-ipi=1 "
    "timebase-hz=24000000 native-source-storage=1 native-ufs-root=1 storage-probe=1 "
    "vc-text=0 qcom-usb-debug=1 qcom-usb-ctl=1 -enable_kprintf_spam log=0 "
    "data-persist=0 data-reset=0 sheng-video=0 offline-mobile-graphics-load=1 "
    "offline-legacy-register=1 offline-legacy-phase=4 offline-legacy-gop=1 "
    "offline-legacy-pm=1 offline-legacy-validate=1 offline-legacy-transfer=1 "
    "offline-legacy-retire=1 io=0x8 armcpu-edge=1 nt01-gmu-start=1 vsync-fixed=1 "
    "fb-gpu=1 offline-key-events=1 aks=1 aks-sls=3 kern.maxvnodes=65536 "
    "native-ufs-spin-us=1000 no-lc=1 lite=1 fb-bgra=1 offline-mobile-graphics-client=1 "
    "wallpaper-freeze=1 native-ufs-wait=1 battery=1 adsp=3 charge-auth=0 log-power=1 "
    "usb-sdp-ma=900 nt01-gx-lvl=12 cpufreq=3 dpu-scanout=2 nt01-gpu-llcc=1 tum=d "
    "touch=4 gpu-purge=0 metal-flow=6 nt01-wifi=1 audio=5";
  char   tok[2048];
  char   out[NT01_BOOTARGS_MAX_EXPANDED];
  size_t out_len = 0;

  /* 1. Plain passthrough */
  assert(nt01_bootargs_expand(desktop_common, out, sizeof(out), &out_len) == NT01_ZBA_PLAIN);
  assert(out_len == strlen(desktop_common));

  /* 2. Stored block (level=0) on <=600B, fixed Huffman (Z_FIXED), dynamic Huffman (Z_DEFAULT_STRATEGY), dict & no-dict */
  {
    char short_args[512];
    memcpy(short_args, desktop_common, 400);
    short_args[400] = '\0';
    build_zba_token(short_args, 0, 0, Z_DEFAULT_STRATEGY, tok, sizeof(tok));
    int rc = nt01_bootargs_expand(tok, out, sizeof(out), &out_len);
    assert(rc == NT01_ZBA_EXPANDED);
    assert(out_len == 400u && strcmp(out, short_args) == 0);
  }
  int modes[3][3] = {
    {0, 6, Z_FIXED},
    {0, 9, Z_DEFAULT_STRATEGY},
    {1, 9, Z_DEFAULT_STRATEGY},
  };
  for (int m = 0; m < 3; m++) {
    build_zba_token(desktop_common, modes[m][0], modes[m][1], modes[m][2], tok, sizeof(tok));
    int rc = nt01_bootargs_expand(tok, out, sizeof(out), &out_len);
    assert(rc == NT01_ZBA_EXPANDED);
    assert(out_len == strlen(desktop_common));
    assert(strcmp(out, desktop_common) == 0);
  }

  /* 3. Mixed tokens + exact out_cap boundaries */
  char combined[2048];
  snprintf(combined, sizeof(combined), "early=1 %s nt01-zba-probe=4242", tok);
  assert(nt01_bootargs_expand(combined, out, sizeof(out), &out_len) == NT01_ZBA_EXPANDED);
  char expected_mix[2048];
  snprintf(expected_mix, sizeof(expected_mix), "early=1 %s nt01-zba-probe=4242", desktop_common);
  assert(out_len == strlen(expected_mix));
  assert(strcmp(out, expected_mix) == 0);

  /* Exact out_cap boundary: out_len + 1 succeeds, out_len fails */
  char *exact = malloc(out_len + 1u);
  assert(exact != NULL);
  assert(nt01_bootargs_expand(combined, exact, out_len + 1u, &out_len) == NT01_ZBA_EXPANDED);
  assert(nt01_bootargs_expand(combined, exact, out_len, &out_len) == NT01_ZBA_ERR_OVERFLOW);
  free(exact);

  /* 4. Overlapping RLE & 4095-byte max length */
  char long_rle[NT01_BOOTARGS_MAX_EXPANDED];
  size_t pos = 0;
  strcpy(long_rle, desktop_common);
  pos = strlen(long_rle);
  long_rle[pos++] = ' ';
  while (pos + 20u < 4095u) {
    memcpy(long_rle + pos, "nt01-pad=aaaaaaaaaa ", 20);
    pos += 20;
  }
  while (pos < 4094u) {
    long_rle[pos++] = 'x';
  }
  long_rle[pos] = '\0';
  assert(strlen(long_rle) < NT01_BOOTARGS_MAX_EXPANDED);
  build_zba_token(long_rle, 1, 9, Z_DEFAULT_STRATEGY, tok, sizeof(tok));
  assert(strlen(tok) < NT01_BOOTARGS_MAX_WIRE);
  assert(nt01_bootargs_expand(tok, out, sizeof(out), &out_len) == NT01_ZBA_EXPANDED);
  assert(out_len == strlen(long_rle));
  assert(strcmp(out, long_rle) == 0);
}

static void
test_error_injections(void)
{
  char    tok[2048];
  char    out[NT01_BOOTARGS_MAX_EXPANDED];
  size_t  out_len = 0;

  build_zba_token("debug=0x14e vsync=144", 1, 9, Z_DEFAULT_STRATEGY, tok, sizeof(tok));
  assert(nt01_bootargs_expand(tok, out, sizeof(out), &out_len) == NT01_ZBA_EXPANDED);

  /* 1. Corrupt last Base85 char -> CRC or DEFLATE or B85 failure */
  char bad_char[2048];
  strcpy(bad_char, tok);
  bad_char[strlen(bad_char) - 1u] = (bad_char[strlen(bad_char) - 1u] == '0') ? '1' : '0';
  assert(nt01_bootargs_expand(bad_char, out, sizeof(out), &out_len) < 0);

  /* 2. Truncated stream */
  char trunc[2048];
  strcpy(trunc, tok);
  trunc[strlen(trunc) - 3u] = '\0';
  assert(nt01_bootargs_expand(trunc, out, sizeof(out), &out_len) < 0);

  /* 3. Non-ASCII payload inside compressed stream */
  uint8_t bad_ascii_plain[8] = {'a', '=', 0x01, 'b', 0};
  uint8_t pkt[128];
  pkt[0] = 4;
  pkt[1] = 0;
  uint16_t crc = nt01_bootargs_crc16(bad_ascii_plain, 4);
  pkt[2] = (uint8_t)(crc & 0xffu);
  pkt[3] = (uint8_t)(crc >> 8);
  size_t clen = zlib_raw_compress(bad_ascii_plain, 4, NULL, 0, 9, Z_DEFAULT_STRATEGY, pkt + 4, sizeof(pkt) - 4);
  char bad_ascii_tok[256] = "zba0:";
  size_t blen = 0;
  assert(nt01_bootargs_b85_encode(pkt, 4 + clen, bad_ascii_tok + 5, sizeof(bad_ascii_tok) - 5, &blen) == 0);
  bad_ascii_tok[5 + blen] = '\0';
  assert(nt01_bootargs_expand(bad_ascii_tok, out, sizeof(out), &out_len) == NT01_ZBA_ERR_ASCII);

  /* 4. BTYPE=3 invalid deflate block */
  uint8_t btype3_pkt[8] = {4, 0, 0, 0, 0x07, 0x00};
  char btype3_tok[64] = "zba0:";
  assert(nt01_bootargs_b85_encode(btype3_pkt, 6, btype3_tok + 5, sizeof(btype3_tok) - 5, &blen) == 0);
  btype3_tok[5 + blen] = '\0';
  assert(nt01_bootargs_expand(btype3_tok, out, sizeof(out), &out_len) == NT01_ZBA_ERR_DEFLATE);

  /* 5. CRC mismatch with valid deflate */
  uint8_t ok_plain[] = "debug=1";
  pkt[0] = 7;
  pkt[1] = 0;
  crc = nt01_bootargs_crc16(ok_plain, 7) ^ 0x0001u;
  pkt[2] = (uint8_t)(crc & 0xffu);
  pkt[3] = (uint8_t)(crc >> 8);
  clen = zlib_raw_compress(ok_plain, 7, NULL, 0, 9, Z_DEFAULT_STRATEGY, pkt + 4, sizeof(pkt) - 4);
  char crc_tok[256] = "zba0:";
  assert(nt01_bootargs_b85_encode(pkt, 4 + clen, crc_tok + 5, sizeof(crc_tok) - 5, &blen) == 0);
  crc_tok[5 + blen] = '\0';
  assert(nt01_bootargs_expand(crc_tok, out, sizeof(out), &out_len) == NT01_ZBA_ERR_CRC);
}

int
main(int argc, char **argv)
{
  if (argc == 2 && strcmp(argv[1], "--decode") == 0) {
    char   in[NT01_BOOTARGS_MAX_EXPANDED];
    char   out[NT01_BOOTARGS_MAX_EXPANDED];
    size_t n = fread(in, 1, sizeof(in) - 1u, stdin);
    size_t out_len = 0;
    int    rc;

    while (n > 0u && (in[n - 1u] == '\n' || in[n - 1u] == '\r')) {
      n--;
    }
    in[n] = '\0';
    rc = nt01_bootargs_expand(in, out, sizeof(out), &out_len);
    if (rc < 0) {
      fprintf(stderr, "DECODE ERROR %d\n", rc);
      return 2;
    }
    if (rc == NT01_ZBA_PLAIN) {
      fwrite(in, 1, n, stdout);
    } else {
      fwrite(out, 1, out_len, stdout);
    }
    return 0;
  }

  test_b85_roundtrip_and_errors();
  test_inflate_modes_and_roundtrips();
  test_error_injections();
  printf("ALL BOOTARGS CODEC HOST TESTS PASSED\n");
  return 0;
}
