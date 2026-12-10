/* SPDX-License-Identifier: MIT */
#ifndef QUL_MUX_H
#define QUL_MUX_H

#include "qul/protocol.h"
#include "qul/ring.h"
#include "qul_lz4.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef size_t (*qul_tx_sink_fn)(void *cookie, const void *bytes, size_t len);
typedef void (*qul_rx_frame_fn)(void *cookie, const struct qul_wire_header *hdr,
                                const uint8_t *payload);

size_t qul_mux_encode_frame(uint8_t *out, size_t out_cap,
                            uint8_t channel, uint8_t flags, uint16_t seq,
                            const void *payload, uint32_t len);

/* Streaming byte-level decoder with automatic resync on noise/corruption. */
enum qul_decoder_state {
    QUL_DEC_SYNC = 0,
    QUL_DEC_HEADER = 1,
    QUL_DEC_PAYLOAD = 2
};

struct qul_mux_decoder {
    uint8_t state;
    uint32_t magic_shift;
    size_t sync_bytes;
    uint8_t hdr_buf[QUL_WIRE_HEADER_BYTES];
    size_t hdr_pos;
    struct qul_wire_header cur;
    uint8_t payload[QUL_WIRE_MAX_PAYLOAD];
    size_t payload_pos;
    uint64_t frames_ok;
    uint64_t bad_crc;
    uint64_t resyncs;
};

void qul_mux_decoder_init(struct qul_mux_decoder *dec);

size_t qul_mux_decoder_feed(struct qul_mux_decoder *dec,
                            const uint8_t *data, size_t len,
                            qul_rx_frame_fn on_frame, void *cookie);

/* Screenshot LZ4 chunk streamer */
#define QUL_SNAP_CHUNK_BYTES 16384u

struct qul_snap_streamer {
    uint8_t active;
    uint8_t meta_pending;
    uint8_t eof_pending;
    struct qul_snap_meta meta;
    const uint8_t *data;
    uint32_t offset;
};

void qul_snap_streamer_init(struct qul_snap_streamer *ss);

int qul_snap_streamer_prepare(struct qul_snap_streamer *ss,
                              uint32_t frame_id, uint32_t width, uint32_t height,
                              uint8_t pixel_fmt, const uint8_t *raw_pixels,
                              uint32_t raw_bytes, uint8_t *comp_buf,
                              size_t comp_buf_cap, struct qul_lz4_scratch *scratch);

/* Fair multi-channel TX scheduler */
#define QUL_MUX_CTRL_SLOTS 8u
#define QUL_MUX_CTRL_MAX_BYTES 512u

struct qul_mux_ctrl_msg {
    uint8_t channel;
    uint8_t flags;
    uint16_t len;
    uint8_t data[QUL_MUX_CTRL_MAX_BYTES];
};

struct qul_mux_scheduler {
    QulArena *arena;
    struct qul_snap_streamer *snap;
    uint16_t seq[256];
    struct qul_mux_ctrl_msg ctrl_q[QUL_MUX_CTRL_SLOTS];
    uint8_t ctrl_head;
    uint8_t ctrl_tail;
    uint8_t ctrl_count;
    uint8_t fw_eof_sent;
    uint32_t snap_bytes_quota_per_step;
};

void qul_mux_scheduler_init(struct qul_mux_scheduler *sched,
                            QulArena *arena,
                            struct qul_snap_streamer *snap);

int qul_mux_enqueue_ctrl(struct qul_mux_scheduler *sched,
                         uint8_t channel, uint8_t flags,
                         const void *data, uint16_t len);

/*
 * Pump queued frames into `sink` up to `tx_budget` bytes.
 * Returns total raw wire bytes handed to `sink`.
 */
size_t qul_mux_scheduler_step(struct qul_mux_scheduler *sched,
                              qul_tx_sink_fn sink, void *sink_cookie,
                              size_t tx_budget);

#ifdef __cplusplus
}
#endif

#endif /* QUL_MUX_H */
