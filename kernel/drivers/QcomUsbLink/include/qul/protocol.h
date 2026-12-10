/* SPDX-License-Identifier: MIT */
#ifndef QUL_PROTOCOL_H
#define QUL_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QUL_WIRE_MAGIC UINT32_C(0x314c5551) /* "QUL1" little-endian */
#define QUL_WIRE_HEADER_BYTES 16u
#define QUL_WIRE_MAX_PAYLOAD (64u * 1024u)

enum qul_channel {
    QUL_CH_FW_LOG    = 0x01u,
    QUL_CH_KERN_LOG  = 0x02u,
    QUL_CH_IOS_LOG   = 0x03u,
    QUL_CH_CTRL_REQ  = 0x10u,
    QUL_CH_CTRL_RSP  = 0x11u,
    QUL_CH_INPUT     = 0x20u,
    QUL_CH_SNAP_META = 0x30u,
    QUL_CH_SNAP_DATA = 0x31u,
    QUL_CH_HANDOFF   = 0x40u
};

#define QUL_FLAG_COMPRESSED 0x01u
#define QUL_FLAG_EOF        0x02u
#define QUL_FLAG_URGENT     0x04u

enum qul_ctrl_opcode {
    QUL_CTRL_HELLO            = 0x01u,
    QUL_CTRL_PING             = 0x02u,
    QUL_CTRL_STATS            = 0x03u,
    QUL_CTRL_REPLAY_FW        = 0x04u,
    QUL_CTRL_SET_OSLOG_FILTER = 0x05u,
    QUL_CTRL_SNAP_REQ         = 0x06u,
    QUL_CTRL_HANDOFF_IOS      = 0x07u,
    QUL_CTRL_REBOOT           = 0x08u
};

enum qul_ctrl_status {
    QUL_STATUS_OK          = 0u,
    QUL_STATUS_ERR_BAD_ARG = 1u,
    QUL_STATUS_ERR_BUSY    = 2u,
    QUL_STATUS_ERR_UNSUP   = 3u,
    QUL_STATUS_ERR_IO      = 4u
};

enum qul_input_type {
    QUL_INPUT_TOUCH_CONTACT = 1u,
    QUL_INPUT_SWIPE         = 2u,
    QUL_INPUT_KEY           = 3u,
    QUL_INPUT_BUTTON        = 4u
};

enum qul_snap_encoding {
    QUL_SNAP_ENC_RAW = 0u,
    QUL_SNAP_ENC_LZ4 = 1u
};

enum qul_pixel_fmt {
    QUL_PIX_RGB24  = 1u,
    QUL_PIX_BGRA32 = 2u,
    QUL_PIX_RGBA32 = 3u
};

/* 16-byte wire header layout (little-endian on wire). */
struct qul_wire_header {
    uint32_t magic;
    uint8_t  channel;
    uint8_t  flags;
    uint16_t seq;
    uint32_t length;
    uint32_t crc32c; /* CRC32C of payload bytes; 0 if length == 0 */
};

struct qul_ctrl_header {
    uint16_t opcode;
    uint16_t status;
    uint32_t arg0;
    uint32_t arg1;
};

struct qul_input_packet {
    uint8_t  type;
    uint8_t  action;   /* 0=up/release, 1=down/press, 2=move */
    uint8_t  slot;     /* contact id or modifier mask */
    uint8_t  reserved;
    uint16_t x0;
    uint16_t y0;
    uint16_t x1;
    uint16_t y1;
    uint16_t frames;   /* for swipe */
    uint16_t code;     /* HID keycode or button id */
};

struct qul_snap_meta {
    uint32_t frame_id;
    uint32_t width;
    uint32_t height;
    uint32_t raw_bytes;
    uint32_t encoded_bytes;
    uint32_t raw_crc32c;
    uint8_t  pixel_fmt;
    uint8_t  encoding;
    uint16_t reserved;
};

struct qul_handoff_notice {
    uint32_t next_mode;
    uint32_t reason;
    uint32_t usb_vid;
    uint32_t usb_pid;
};

/* Unaligned-safe little-endian wire packing helpers. */
static inline void qul_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void qul_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint16_t qul_get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t qul_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void qul_pack_wire_header(uint8_t out[QUL_WIRE_HEADER_BYTES],
                                        const struct qul_wire_header *h)
{
    qul_put_le32(out + 0, h->magic);
    out[4] = h->channel;
    out[5] = h->flags;
    qul_put_le16(out + 6, h->seq);
    qul_put_le32(out + 8, h->length);
    qul_put_le32(out + 12, h->crc32c);
}

static inline void qul_unpack_wire_header(const uint8_t in[QUL_WIRE_HEADER_BYTES],
                                          struct qul_wire_header *h)
{
    h->magic = qul_get_le32(in + 0);
    h->channel = in[4];
    h->flags = in[5];
    h->seq = qul_get_le16(in + 6);
    h->length = qul_get_le32(in + 8);
    h->crc32c = qul_get_le32(in + 12);
}

uint32_t qul_crc32c(uint32_t init, const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* QUL_PROTOCOL_H */
