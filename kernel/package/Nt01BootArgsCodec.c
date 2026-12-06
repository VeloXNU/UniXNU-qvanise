#include "Nt01BootArgsCodec.h"

#define NT01_ZBA_MAX_BITS   15u
#define NT01_ZBA_MAX_SYMS   288u
#define NT01_ZBA_RAW_CAP    1024u

struct nt01_huff {
  uint16_t counts[NT01_ZBA_MAX_BITS + 1u];
  uint16_t symbols[NT01_ZBA_MAX_SYMS];
};

struct nt01_huff_tables {
  struct nt01_huff litlen;
  struct nt01_huff dist;
  struct nt01_huff codelen;
  uint8_t          lengths[320];
};

struct nt01_bit_reader {
  const uint8_t *src;
  size_t        len;
  size_t        pos;
  uint32_t      buf;
  uint32_t      cnt;
};

#ifdef NT01_XNU_KERNEL
static struct nt01_huff_tables g_nt01_huff_scratch __attribute__((section("__BOOTDATA,__data"))) = {0};
static uint8_t                 g_nt01_raw_scratch[NT01_ZBA_RAW_CAP] __attribute__((section("__BOOTDATA,__data"))) = {0};
#endif

static const uint8_t g_nt01_b85_dec[128] = {
  0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
  0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
  0xff,   67, 0xff, 0xff,   82,   81,   71, 0xff,   74,   75,   69,   65, 0xff,   63,   62,   68,
     0,    1,    2,    3,    4,    5,    6,    7,    8,    9,   64, 0xff,   72, 0xff,   73,   70,
    80,   36,   37,   38,   39,   40,   41,   42,   43,   44,   45,   46,   47,   48,   49,   50,
    51,   52,   53,   54,   55,   56,   57,   58,   59,   60,   61,   76, 0xff,   77,   66,   84,
  0xff,   10,   11,   12,   13,   14,   15,   16,   17,   18,   19,   20,   21,   22,   23,   24,
    25,   26,   27,   28,   29,   30,   31,   32,   33,   34,   35,   78, 0xff,   79,   83, 0xff
};

static const uint8_t g_nt01_cl_order[19] = {
  16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static const uint16_t g_nt01_len_base[29] = {
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static const uint8_t g_nt01_len_extra[29] = {
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static const uint16_t g_nt01_dist_base[30] = {
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static const uint8_t g_nt01_dist_extra[30] = {
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

NT01_BOOTARGS_TEXT static size_t
nt01_cstr_len(const char *s, size_t max_len)
{
  size_t n = 0;

  while (n < max_len && s[n] != '\0') {
    n++;
  }
  return n;
}

NT01_BOOTARGS_TEXT static int
nt01_is_space(char ch)
{
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

NT01_BOOTARGS_TEXT static int
nt01_token_zba_ver(const char *tok, size_t len)
{
  if (len >= 5u && tok[0] == 'z' && tok[1] == 'b' && tok[2] == 'a' && tok[4] == ':') {
    if (tok[3] == '0') {
      return 0;
    }
    if (tok[3] == '1') {
      return 1;
    }
  }
  return -1;
}

NT01_BOOTARGS_TEXT uint16_t
nt01_bootargs_crc16(const uint8_t *data, size_t len)
{
  uint16_t crc = 0xffffu;
  size_t   i;
  unsigned b;

  for (i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (b = 0; b < 8u; b++) {
      if ((crc & 0x8000u) != 0u) {
        crc = (uint16_t)((crc << 1) ^ 0x1021u);
      } else {
        crc = (uint16_t)(crc << 1);
      }
    }
  }
  return crc;
}

NT01_BOOTARGS_TEXT int
nt01_bootargs_b85_decode(
  const char *src,
  size_t     src_len,
  uint8_t    *dst,
  size_t     dst_cap,
  size_t     *dst_len)
{
  size_t pos = 0;
  size_t out = 0;

  if (src == NULL || dst == NULL || dst_len == NULL) {
    return NT01_ZBA_ERR_ARG;
  }
  *dst_len = 0;
  if ((src_len % 5u) == 1u) {
    return NT01_ZBA_ERR_B85;
  }

  while (pos < src_len) {
    size_t   rem = src_len - pos;
    size_t   chunk = rem >= 5u ? 5u : rem;
    size_t   emit = chunk - 1u;
    uint64_t acc = 0;
    size_t   i;

    for (i = 0; i < chunk; i++) {
      uint8_t ch = (uint8_t)src[pos + i];
      uint8_t d;
      if (ch >= 128u) {
        return NT01_ZBA_ERR_B85;
      }
      d = g_nt01_b85_dec[ch];
      if (d >= 85u) {
        return NT01_ZBA_ERR_B85;
      }
      acc = acc * 85u + (uint64_t)d;
    }
    for (i = chunk; i < 5u; i++) {
      acc = acc * 85u + 84u;
    }
    if (acc > 0xffffffffULL) {
      return NT01_ZBA_ERR_B85;
    }
    if (out + emit > dst_cap) {
      return NT01_ZBA_ERR_OVERFLOW;
    }
    for (i = 0; i < emit; i++) {
      dst[out + i] = (uint8_t)((acc >> (24u - i * 8u)) & 0xffu);
    }
    out += emit;
    pos += chunk;
  }

  *dst_len = out;
  return 0;
}

#ifndef NT01_XNU_KERNEL
int
nt01_bootargs_b85_encode(
  const uint8_t *src,
  size_t        src_len,
  char          *dst,
  size_t        dst_cap,
  size_t        *dst_len)
{
  static const char alpha[] = NT01_BOOTARGS_B85_ALPHABET;
  size_t            pos = 0;
  size_t            out = 0;

  if (src == NULL || dst == NULL || dst_len == NULL) {
    return NT01_ZBA_ERR_ARG;
  }
  *dst_len = 0;

  while (pos < src_len) {
    size_t   rem = src_len - pos;
    size_t   chunk = rem >= 4u ? 4u : rem;
    size_t   emit = chunk + 1u;
    uint32_t val = 0;
    char     digits[5];
    size_t   i;

    for (i = 0; i < 4u; i++) {
      uint8_t b = (i < chunk) ? src[pos + i] : 0u;
      val = (val << 8) | (uint32_t)b;
    }
    for (i = 5u; i > 0u; i--) {
      digits[i - 1u] = alpha[val % 85u];
      val /= 85u;
    }
    if (out + emit > dst_cap) {
      return NT01_ZBA_ERR_OVERFLOW;
    }
    for (i = 0; i < emit; i++) {
      dst[out + i] = digits[i];
    }
    out += emit;
    pos += chunk;
  }

  if (out < dst_cap) {
    dst[out] = '\0';
  }
  *dst_len = out;
  return 0;
}
#endif

NT01_BOOTARGS_TEXT static int
nt01_read_bits(struct nt01_bit_reader *br, uint32_t nbits, uint32_t *out)
{
  while (br->cnt < nbits) {
    if (br->pos >= br->len) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    br->buf |= ((uint32_t)br->src[br->pos++]) << br->cnt;
    br->cnt += 8u;
  }
  *out = br->buf & ((1u << nbits) - 1u);
  br->buf >>= nbits;
  br->cnt -= nbits;
  return 0;
}

NT01_BOOTARGS_TEXT static void
nt01_align_byte(struct nt01_bit_reader *br)
{
  uint32_t drop = br->cnt & 7u;

  br->buf >>= drop;
  br->cnt -= drop;
}

NT01_BOOTARGS_TEXT static int
nt01_read_aligned_u16(struct nt01_bit_reader *br, uint16_t *out)
{
  uint32_t lo;
  uint32_t hi;

  if (nt01_read_bits(br, 8u, &lo) != 0 || nt01_read_bits(br, 8u, &hi) != 0) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  *out = (uint16_t)(lo | (hi << 8));
  return 0;
}

NT01_BOOTARGS_TEXT static int
nt01_build_huff(
  struct nt01_huff *h,
  const uint8_t    *lengths,
  uint32_t         num_syms,
  int              allow_empty,
  int              *is_empty)
{
  uint16_t offs[NT01_ZBA_MAX_BITS + 1u];
  uint32_t bit;
  uint32_t sym;
  int32_t  left;
  uint32_t total = 0;

  if (num_syms > NT01_ZBA_MAX_SYMS) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  for (bit = 0; bit <= NT01_ZBA_MAX_BITS; bit++) {
    h->counts[bit] = 0;
  }
  for (sym = 0; sym < num_syms; sym++) {
    uint8_t l = lengths[sym];
    if (l > NT01_ZBA_MAX_BITS) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    h->counts[l]++;
    if (l != 0u) {
      total++;
    }
  }
  if (total == 0u) {
    if (is_empty != NULL) {
      *is_empty = 1;
    }
    return allow_empty ? 0 : NT01_ZBA_ERR_DEFLATE;
  }
  if (is_empty != NULL) {
    *is_empty = 0;
  }

  left = 1;
  for (bit = 1; bit <= NT01_ZBA_MAX_BITS; bit++) {
    left <<= 1;
    left -= (int32_t)h->counts[bit];
    if (left < 0) {
      return NT01_ZBA_ERR_DEFLATE;
    }
  }

  offs[1] = 0;
  for (bit = 1; bit < NT01_ZBA_MAX_BITS; bit++) {
    offs[bit + 1u] = (uint16_t)(offs[bit] + h->counts[bit]);
  }
  for (sym = 0; sym < num_syms; sym++) {
    uint8_t l = lengths[sym];
    if (l != 0u) {
      h->symbols[offs[l]++] = (uint16_t)sym;
    }
  }
  return 0;
}

NT01_BOOTARGS_TEXT static int
nt01_decode_sym(struct nt01_bit_reader *br, const struct nt01_huff *h, uint32_t *sym_out)
{
  int32_t  code = 0;
  int32_t  first = 0;
  int32_t  index = 0;
  uint32_t len;

  for (len = 1; len <= NT01_ZBA_MAX_BITS; len++) {
    uint32_t bit = 0;
    int32_t  count;

    if (nt01_read_bits(br, 1u, &bit) != 0) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    code |= (int32_t)bit;
    count = (int32_t)h->counts[len];
    if (code - count < first) {
      *sym_out = h->symbols[index + (code - first)];
      return 0;
    }
    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return NT01_ZBA_ERR_DEFLATE;
}

NT01_BOOTARGS_TEXT static int
nt01_build_fixed_trees(struct nt01_huff_tables *t)
{
  uint32_t i;
  int      empty = 0;

  for (i = 0; i < 144u; i++) {
    t->lengths[i] = 8u;
  }
  for (; i < 256u; i++) {
    t->lengths[i] = 9u;
  }
  for (; i < 280u; i++) {
    t->lengths[i] = 7u;
  }
  for (; i < 288u; i++) {
    t->lengths[i] = 8u;
  }
  if (nt01_build_huff(&t->litlen, t->lengths, 288u, 0, &empty) != 0) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  for (i = 0; i < 32u; i++) {
    t->lengths[i] = 5u;
  }
  return nt01_build_huff(&t->dist, t->lengths, 32u, 0, &empty);
}

NT01_BOOTARGS_TEXT static int
nt01_build_dynamic_trees(struct nt01_bit_reader *br, struct nt01_huff_tables *t, int *dist_empty)
{
  uint32_t hlit_r = 0;
  uint32_t hdist_r = 0;
  uint32_t hclen_r = 0;
  uint32_t hlit;
  uint32_t hdist;
  uint32_t hclen;
  uint32_t total;
  uint32_t idx;
  int      empty = 0;

  if (nt01_read_bits(br, 5u, &hlit_r) != 0 ||
      nt01_read_bits(br, 5u, &hdist_r) != 0 ||
      nt01_read_bits(br, 4u, &hclen_r) != 0) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  hlit = hlit_r + 257u;
  hdist = hdist_r + 1u;
  hclen = hclen_r + 4u;
  if (hlit > 286u || hdist > 30u || hclen > 19u) {
    return NT01_ZBA_ERR_DEFLATE;
  }

  for (idx = 0; idx < 19u; idx++) {
    t->lengths[idx] = 0u;
  }
  for (idx = 0; idx < hclen; idx++) {
    uint32_t v = 0;
    if (nt01_read_bits(br, 3u, &v) != 0) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    t->lengths[g_nt01_cl_order[idx]] = (uint8_t)v;
  }
  if (nt01_build_huff(&t->codelen, t->lengths, 19u, 0, &empty) != 0) {
    return NT01_ZBA_ERR_DEFLATE;
  }

  total = hlit + hdist;
  idx = 0;
  while (idx < total) {
    uint32_t sym = 0;
    uint32_t extra = 0;
    uint32_t rep = 0;
    uint8_t  val = 0;

    if (nt01_decode_sym(br, &t->codelen, &sym) != 0) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    if (sym < 16u) {
      t->lengths[idx++] = (uint8_t)sym;
      continue;
    }
    if (sym == 16u) {
      if (idx == 0u || nt01_read_bits(br, 2u, &extra) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      val = t->lengths[idx - 1u];
      rep = 3u + extra;
    } else if (sym == 17u) {
      if (nt01_read_bits(br, 3u, &extra) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      val = 0u;
      rep = 3u + extra;
    } else if (sym == 18u) {
      if (nt01_read_bits(br, 7u, &extra) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      val = 0u;
      rep = 11u + extra;
    } else {
      return NT01_ZBA_ERR_DEFLATE;
    }
    if (idx + rep > total) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    while (rep-- > 0u) {
      t->lengths[idx++] = val;
    }
  }

  if (t->lengths[256] == 0u) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  if (nt01_build_huff(&t->litlen, t->lengths, hlit, 0, &empty) != 0) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  return nt01_build_huff(&t->dist, t->lengths + hlit, hdist, 1, dist_empty);
}

NT01_BOOTARGS_TEXT int
nt01_bootargs_inflate_raw(
  const uint8_t *src,
  size_t        src_len,
  const uint8_t *dict,
  size_t        dict_len,
  uint8_t       *dst,
  size_t        dst_cap,
  size_t        *dst_len)
{
  struct nt01_bit_reader br;
#ifdef NT01_XNU_KERNEL
  struct nt01_huff_tables *t = &g_nt01_huff_scratch;
#else
  struct nt01_huff_tables local_tables;
  struct nt01_huff_tables *t = &local_tables;
#endif
  size_t   out_pos = 0;
  uint32_t bfinal = 0;

  if (src == NULL || dst == NULL || dst_len == NULL) {
    return NT01_ZBA_ERR_ARG;
  }
  *dst_len = 0;

  br.src = src;
  br.len = src_len;
  br.pos = 0;
  br.buf = 0;
  br.cnt = 0;

  do {
    uint32_t btype = 0;
    int      dist_empty = 0;

    if (nt01_read_bits(&br, 1u, &bfinal) != 0 || nt01_read_bits(&br, 2u, &btype) != 0) {
      return NT01_ZBA_ERR_DEFLATE;
    }
    if (btype == 0u) {
      uint16_t len = 0;
      uint16_t nlen = 0;
      uint16_t k;

      nt01_align_byte(&br);
      if (nt01_read_aligned_u16(&br, &len) != 0 || nt01_read_aligned_u16(&br, &nlen) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      if ((uint16_t)(len ^ nlen) != 0xffffu) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      if (out_pos + (size_t)len > dst_cap) {
        return NT01_ZBA_ERR_OVERFLOW;
      }
      for (k = 0; k < len; k++) {
        uint32_t byte_v = 0;
        if (nt01_read_bits(&br, 8u, &byte_v) != 0) {
          return NT01_ZBA_ERR_DEFLATE;
        }
        dst[out_pos++] = (uint8_t)byte_v;
      }
      continue;
    }

    if (btype == 1u) {
      if (nt01_build_fixed_trees(t) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
    } else if (btype == 2u) {
      if (nt01_build_dynamic_trees(&br, t, &dist_empty) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
    } else {
      return NT01_ZBA_ERR_DEFLATE;
    }

    for (;;) {
      uint32_t sym = 0;
      uint32_t len_idx;
      uint32_t len_ex = 0;
      uint32_t match_len;
      uint32_t dsym = 0;
      uint32_t d_ex = 0;
      size_t   dist;
      size_t   k;

      if (nt01_decode_sym(&br, &t->litlen, &sym) != 0) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      if (sym < 256u) {
        if (out_pos >= dst_cap) {
          return NT01_ZBA_ERR_OVERFLOW;
        }
        dst[out_pos++] = (uint8_t)sym;
        continue;
      }
      if (sym == 256u) {
        break;
      }
      if (sym > 285u) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      len_idx = sym - 257u;
      if (g_nt01_len_extra[len_idx] > 0u) {
        if (nt01_read_bits(&br, g_nt01_len_extra[len_idx], &len_ex) != 0) {
          return NT01_ZBA_ERR_DEFLATE;
        }
      }
      match_len = (uint32_t)g_nt01_len_base[len_idx] + len_ex;

      if (dist_empty != 0 || nt01_decode_sym(&br, &t->dist, &dsym) != 0 || dsym >= 30u) {
        return NT01_ZBA_ERR_DEFLATE;
      }
      if (g_nt01_dist_extra[dsym] > 0u) {
        if (nt01_read_bits(&br, g_nt01_dist_extra[dsym], &d_ex) != 0) {
          return NT01_ZBA_ERR_DEFLATE;
        }
      }
      dist = (size_t)g_nt01_dist_base[dsym] + (size_t)d_ex;
      if (out_pos + (size_t)match_len > dst_cap) {
        return NT01_ZBA_ERR_OVERFLOW;
      }

      for (k = 0; k < (size_t)match_len; k++) {
        uint8_t b;
        if (dist <= out_pos) {
          b = dst[out_pos - dist];
        } else {
          size_t back = dist - out_pos;
          if (dict == NULL || back > dict_len) {
            return NT01_ZBA_ERR_DEFLATE;
          }
          b = dict[dict_len - back];
        }
        dst[out_pos++] = b;
      }
    }
  } while (bfinal == 0u);

  if (br.pos != br.len) {
    return NT01_ZBA_ERR_DEFLATE;
  }
  *dst_len = out_pos;
  return 0;
}

NT01_BOOTARGS_TEXT int
nt01_bootargs_expand(
  const char *in,
  char       *out,
  size_t     out_cap,
  size_t     *out_len)
{
  static const char dict_v1[] = NT01_BOOTARGS_DICT_V1;
#ifndef NT01_XNU_KERNEL
  uint8_t raw_buf[NT01_ZBA_RAW_CAP];
#else
  uint8_t *raw_buf = g_nt01_raw_scratch;
#endif
  size_t in_len;
  size_t pos;
  size_t out_pos = 0;
  int    has_zba = 0;

  if (out_len != NULL) {
    *out_len = 0;
  }
  if (in == NULL || out == NULL || out_cap == 0u) {
    return NT01_ZBA_ERR_ARG;
  }

  in_len = nt01_cstr_len(in, NT01_BOOTARGS_MAX_EXPANDED);
  pos = 0;
  while (pos < in_len) {
    size_t start;
    size_t tlen;
    while (pos < in_len && nt01_is_space(in[pos])) {
      pos++;
    }
    if (pos >= in_len) {
      break;
    }
    start = pos;
    while (pos < in_len && !nt01_is_space(in[pos])) {
      pos++;
    }
    tlen = pos - start;
    if (nt01_token_zba_ver(in + start, tlen) >= 0) {
      has_zba = 1;
      break;
    }
  }

  if (!has_zba) {
    if (out_len != NULL) {
      *out_len = in_len;
    }
    return NT01_ZBA_PLAIN;
  }

  pos = 0;
  while (pos < in_len) {
    size_t start;
    size_t tlen;
    int    ver;

    while (pos < in_len && nt01_is_space(in[pos])) {
      pos++;
    }
    if (pos >= in_len) {
      break;
    }
    start = pos;
    while (pos < in_len && !nt01_is_space(in[pos])) {
      pos++;
    }
    tlen = pos - start;

    if (out_pos > 0u) {
      if (out_pos + 1u >= out_cap) {
        return NT01_ZBA_ERR_OVERFLOW;
      }
      out[out_pos++] = ' ';
    }

    ver = nt01_token_zba_ver(in + start, tlen);
    if (ver < 0) {
      size_t k;
      if (out_pos + tlen >= out_cap) {
        return NT01_ZBA_ERR_OVERFLOW;
      }
      for (k = 0; k < tlen; k++) {
        out[out_pos++] = in[start + k];
      }
      continue;
    }

    {
      const char    *b85 = in + start + 5u;
      size_t        b85_len = tlen - 5u;
      size_t        raw_len = 0;
      uint16_t      orig_len;
      uint16_t      expected_crc;
      const uint8_t *dict = (ver == 1) ? (const uint8_t *)dict_v1 : NULL;
      size_t        dict_len = (ver == 1) ? (sizeof(dict_v1) - 1u) : 0u;
      size_t        inf_len = 0;
      size_t        k;
      int           rc;

      if (b85_len == 0u) {
        return NT01_ZBA_ERR_B85;
      }
      rc = nt01_bootargs_b85_decode(b85, b85_len, raw_buf, NT01_ZBA_RAW_CAP, &raw_len);
      if (rc != 0) {
        return rc;
      }
      if (raw_len < 5u) {
        return NT01_ZBA_ERR_HEADER;
      }
      orig_len = (uint16_t)((uint16_t)raw_buf[0] | ((uint16_t)raw_buf[1] << 8));
      expected_crc = (uint16_t)((uint16_t)raw_buf[2] | ((uint16_t)raw_buf[3] << 8));
      if (orig_len == 0u || (size_t)orig_len > out_cap - 1u - out_pos) {
        return NT01_ZBA_ERR_OVERFLOW;
      }
      rc = nt01_bootargs_inflate_raw(
        raw_buf + 4u,
        raw_len - 4u,
        dict,
        dict_len,
        (uint8_t *)(out + out_pos),
        (size_t)orig_len,
        &inf_len);
      if (rc != 0) {
        return rc;
      }
      if (inf_len != (size_t)orig_len) {
        return NT01_ZBA_ERR_HEADER;
      }
      if (nt01_bootargs_crc16((const uint8_t *)(out + out_pos), inf_len) != expected_crc) {
        return NT01_ZBA_ERR_CRC;
      }
      for (k = 0; k < inf_len; k++) {
        uint8_t ch = (uint8_t)out[out_pos + k];
        if (ch < 0x20u || ch > 0x7eu) {
          return NT01_ZBA_ERR_ASCII;
        }
      }
      out_pos += inf_len;
    }
  }

  out[out_pos] = '\0';
  if (out_len != NULL) {
    *out_len = out_pos;
  }
  return NT01_ZBA_EXPANDED;
}
