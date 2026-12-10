/* SPDX-License-Identifier: MIT */
#ifndef NT01_USB_SNAP_H
#define NT01_USB_SNAP_H

#include <stddef.h>
#include <stdint.h>

#define NT01_USB_SNAP_ENC_RAW  0u
#define NT01_USB_SNAP_ENC_RLE  1u
#define NT01_USB_SNAP_ENC_ZLIB 2u

#define NT01_USB_SNAP_MAX_CHUNK 1536u
#define NT01_USB_SNAP_WIRE_CAP  2200u

struct Nt01UsbSnapDesc {
    uint32_t width;
    uint32_t height;
    uint32_t scale;
    uint32_t raw_bytes;
    uint32_t encoded_bytes;
    uint32_t crc32;
    uint8_t encoding;
    uint8_t reserved[3];
    const uint8_t *data;
};

static inline int nt01_usb_snap_scale_valid(uint32_t scale)
{
    return scale == 1u || scale == 2u;
}

static inline const char *nt01_usb_snap_encoding_name(uint8_t encoding)
{
    switch (encoding) {
    case NT01_USB_SNAP_ENC_RAW: return "raw";
    case NT01_USB_SNAP_ENC_RLE: return "rle";
    case NT01_USB_SNAP_ENC_ZLIB: return "zlib";
    default: return "unknown";
    }
}

static inline uint32_t nt01_usb_snap_crc32(const void *bytes, size_t count)
{
    const uint8_t *p = (const uint8_t *)bytes;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < count; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static inline size_t nt01_usb_snap_base64_len(size_t in_len)
{
    return ((in_len + 2u) / 3u) * 4u;
}

static inline size_t nt01_usb_snap_base64_encode(const uint8_t *in, size_t in_len,
                                                 char *out, size_t out_cap)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!out || (in_len && !in)) return 0;
    size_t needed = nt01_usb_snap_base64_len(in_len);
    if (needed > out_cap) return 0;
    size_t j = 0;
    for (size_t i = 0; i < in_len; i += 3u) {
        uint32_t a = in[i];
        uint32_t b = (i + 1u < in_len) ? in[i + 1u] : 0u;
        uint32_t c = (i + 2u < in_len) ? in[i + 2u] : 0u;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(triple >> 18) & 0x3fu];
        out[j++] = tbl[(triple >> 12) & 0x3fu];
        out[j++] = (i + 1u < in_len) ? tbl[(triple >> 6) & 0x3fu] : '=';
        out[j++] = (i + 2u < in_len) ? tbl[triple & 0x3fu] : '=';
    }
    return j;
}

/* Encode packed RGB24 into 4-byte [count, R, G, B] runs (count in 1..255).
 * Returns encoded byte length, or 0 if output would not fit or is >= raw_bytes. */
static inline size_t nt01_usb_snap_rle_encode(const uint8_t *rgb, size_t raw_bytes,
                                              uint8_t *out, size_t out_cap)
{
    if (!rgb || !out || !raw_bytes || (raw_bytes % 3u) != 0u) return 0;
    size_t total_px = raw_bytes / 3u;
    size_t at = 0;
    size_t used = 0;
    while (at < total_px) {
        uint8_t r = rgb[3u * at];
        uint8_t g = rgb[3u * at + 1u];
        uint8_t b = rgb[3u * at + 2u];
        size_t run = 1u;
        while (run < 255u && at + run < total_px &&
               rgb[3u * (at + run)] == r &&
               rgb[3u * (at + run) + 1u] == g &&
               rgb[3u * (at + run) + 2u] == b) {
            ++run;
        }
        if (used + 4u > out_cap || used + 4u >= raw_bytes) return 0;
        out[used++] = (uint8_t)run;
        out[used++] = r;
        out[used++] = g;
        out[used++] = b;
        at += run;
    }
    return used;
}

static inline size_t nt01_usb_snap_put_text(char *out, size_t cap, size_t pos, const char *txt)
{
    while (*txt && pos < cap) out[pos++] = *txt++;
    return *txt ? 0u : pos;
}

static inline size_t nt01_usb_snap_put_dec(char *out, size_t cap, size_t pos, uint32_t val)
{
    char tmp[10];
    unsigned n = 0;
    do {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    } while (val);
    if (pos + n > cap) return 0u;
    while (n) out[pos++] = tmp[--n];
    return pos;
}

static inline size_t nt01_usb_snap_put_hex8(char *out, size_t cap, size_t pos, uint32_t val)
{
    static const char hex[] = "0123456789abcdef";
    if (pos + 8u > cap) return 0u;
    for (unsigned i = 0; i < 8u; ++i)
        out[pos + 7u - i] = hex[(val >> (i * 4u)) & 0xfu];
    return pos + 8u;
}

/* Format "\nSXNU1S <id> <offset> <base64> <crc32>\n" into wire[cap]. */
static inline size_t nt01_usb_snap_format_chunk(char *wire, size_t cap,
                                                uint32_t frame_id, uint32_t offset,
                                                const uint8_t *chunk, size_t chunk_len)
{
    if (!wire || !chunk || !chunk_len || chunk_len > NT01_USB_SNAP_MAX_CHUNK) return 0u;
    size_t b64_len = nt01_usb_snap_base64_len(chunk_len);
    if (cap < 1u + 32u + b64_len + 10u) return 0u;
    wire[0] = '\n';
    size_t pos = 1u;
    pos = nt01_usb_snap_put_text(wire, cap, pos, "SXNU1S ");
    if (!pos) return 0u;
    pos = nt01_usb_snap_put_dec(wire, cap, pos, frame_id);
    if (!pos || pos >= cap) return 0u;
    wire[pos++] = ' ';
    pos = nt01_usb_snap_put_dec(wire, cap, pos, offset);
    if (!pos || pos >= cap) return 0u;
    wire[pos++] = ' ';
    if (nt01_usb_snap_base64_encode(chunk, chunk_len, wire + pos, cap - pos) != b64_len) return 0u;
    pos += b64_len;
    uint32_t crc = nt01_usb_snap_crc32(wire + 1u, pos - 1u);
    if (pos + 10u > cap) return 0u;
    wire[pos++] = ' ';
    pos = nt01_usb_snap_put_hex8(wire, cap, pos, crc);
    if (!pos || pos >= cap) return 0u;
    wire[pos++] = '\n';
    return pos;
}

/* Format "\nSXNU1S <id> END <encoded_bytes> <data_crc32> <line_crc32>\n" into wire[cap]. */
static inline size_t nt01_usb_snap_format_end(char *wire, size_t cap,
                                              uint32_t frame_id, uint32_t encoded_bytes,
                                              uint32_t data_crc32)
{
    if (!wire || cap < 80u) return 0u;
    wire[0] = '\n';
    size_t pos = 1u;
    pos = nt01_usb_snap_put_text(wire, cap, pos, "SXNU1S ");
    if (!pos) return 0u;
    pos = nt01_usb_snap_put_dec(wire, cap, pos, frame_id);
    if (!pos) return 0u;
    pos = nt01_usb_snap_put_text(wire, cap, pos, " END ");
    if (!pos) return 0u;
    pos = nt01_usb_snap_put_dec(wire, cap, pos, encoded_bytes);
    if (!pos || pos >= cap) return 0u;
    wire[pos++] = ' ';
    pos = nt01_usb_snap_put_hex8(wire, cap, pos, data_crc32);
    if (!pos) return 0u;
    uint32_t line_crc = nt01_usb_snap_crc32(wire + 1u, pos - 1u);
    if (pos + 10u > cap) return 0u;
    wire[pos++] = ' ';
    pos = nt01_usb_snap_put_hex8(wire, cap, pos, line_crc);
    if (!pos || pos >= cap) return 0u;
    wire[pos++] = '\n';
    return pos;
}

#endif /* NT01_USB_SNAP_H */
