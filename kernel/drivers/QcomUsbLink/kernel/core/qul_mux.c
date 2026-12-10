/* SPDX-License-Identifier: MIT */
#include "qul_mux.h"

static void copy_mem(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

size_t qul_mux_encode_frame(uint8_t *out, size_t out_cap,
                            uint8_t channel, uint8_t flags, uint16_t seq,
                            const void *payload, uint32_t len)
{
    if (!out || len > QUL_WIRE_MAX_PAYLOAD ||
        out_cap < (size_t)QUL_WIRE_HEADER_BYTES + len)
        return 0u;

    struct qul_wire_header hdr;
    hdr.magic = QUL_WIRE_MAGIC;
    hdr.channel = channel;
    hdr.flags = flags;
    hdr.seq = seq;
    hdr.length = len;
    hdr.crc32c = (len > 0u && payload) ? qul_crc32c(0u, payload, len) : 0u;

    qul_pack_wire_header(out, &hdr);
    if (len > 0u && payload)
        copy_mem(out + QUL_WIRE_HEADER_BYTES, (const uint8_t *)payload, len);
    return (size_t)QUL_WIRE_HEADER_BYTES + len;
}

void qul_mux_decoder_init(struct qul_mux_decoder *dec)
{
    if (!dec) return;
    dec->state = QUL_DEC_SYNC;
    dec->magic_shift = 0u;
    dec->sync_bytes = 0u;
    dec->hdr_pos = 0u;
    dec->payload_pos = 0u;
    dec->frames_ok = 0u;
    dec->bad_crc = 0u;
    dec->resyncs = 0u;
}

size_t qul_mux_decoder_feed(struct qul_mux_decoder *dec,
                            const uint8_t *data, size_t len,
                            qul_rx_frame_fn on_frame, void *cookie)
{
    size_t delivered = 0u;
    if (!dec || (!data && len > 0u)) return 0u;

    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i];
        if (dec->state == QUL_DEC_SYNC) {
            dec->magic_shift = (dec->magic_shift >> 8) | ((uint32_t)b << 24);
            dec->sync_bytes++;
            if (dec->magic_shift == QUL_WIRE_MAGIC) {
                if (dec->sync_bytes > 4u)
                    dec->resyncs += (uint64_t)(dec->sync_bytes - 4u);
                dec->sync_bytes = 0u;
                qul_put_le32(dec->hdr_buf, QUL_WIRE_MAGIC);
                dec->hdr_pos = 4u;
                dec->state = QUL_DEC_HEADER;
            }
        } else if (dec->state == QUL_DEC_HEADER) {
            dec->hdr_buf[dec->hdr_pos++] = b;
            if (dec->hdr_pos == QUL_WIRE_HEADER_BYTES) {
                qul_unpack_wire_header(dec->hdr_buf, &dec->cur);
                if (dec->cur.length > QUL_WIRE_MAX_PAYLOAD) {
                    dec->resyncs++;
                    dec->state = QUL_DEC_SYNC;
                    dec->magic_shift = 0u;
                } else if (dec->cur.length == 0u) {
                    if (dec->cur.crc32c == 0u) {
                        dec->frames_ok++;
                        delivered++;
                        if (on_frame) on_frame(cookie, &dec->cur, dec->payload);
                    } else {
                        dec->bad_crc++;
                    }
                    dec->state = QUL_DEC_SYNC;
                    dec->magic_shift = 0u;
                } else {
                    dec->payload_pos = 0u;
                    dec->state = QUL_DEC_PAYLOAD;
                }
            }
        } else if (dec->state == QUL_DEC_PAYLOAD) {
            dec->payload[dec->payload_pos++] = b;
            if (dec->payload_pos == dec->cur.length) {
                uint32_t actual = qul_crc32c(0u, dec->payload, dec->cur.length);
                if (actual == dec->cur.crc32c) {
                    dec->frames_ok++;
                    delivered++;
                    if (on_frame) on_frame(cookie, &dec->cur, dec->payload);
                } else {
                    dec->bad_crc++;
                }
                dec->state = QUL_DEC_SYNC;
                dec->magic_shift = 0u;
            }
        }
    }
    return delivered;
}

void qul_snap_streamer_init(struct qul_snap_streamer *ss)
{
    if (!ss) return;
    ss->active = 0u;
    ss->meta_pending = 0u;
    ss->eof_pending = 0u;
    ss->data = NULL;
    ss->offset = 0u;
}

int qul_snap_streamer_prepare(struct qul_snap_streamer *ss,
                              uint32_t frame_id, uint32_t width, uint32_t height,
                              uint8_t pixel_fmt, const uint8_t *raw_pixels,
                              uint32_t raw_bytes, uint8_t *comp_buf,
                              size_t comp_buf_cap, struct qul_lz4_scratch *scratch)
{
    if (!ss || !raw_pixels || !raw_bytes || !width || !height)
        return 0;

    ss->meta.frame_id = frame_id;
    ss->meta.width = width;
    ss->meta.height = height;
    ss->meta.raw_bytes = raw_bytes;
    ss->meta.pixel_fmt = pixel_fmt;
    ss->meta.reserved = 0u;
    ss->meta.raw_crc32c = qul_crc32c(0u, raw_pixels, raw_bytes);

    size_t comp_len = 0u;
    if (comp_buf && comp_buf_cap >= qul_lz4_compress_bound(raw_bytes)) {
        comp_len = qul_lz4_compress(raw_pixels, raw_bytes, comp_buf, comp_buf_cap, scratch);
    }

    if (comp_len > 0u && comp_len < raw_bytes) {
        ss->meta.encoding = QUL_SNAP_ENC_LZ4;
        ss->meta.encoded_bytes = (uint32_t)comp_len;
        ss->data = comp_buf;
    } else {
        ss->meta.encoding = QUL_SNAP_ENC_RAW;
        ss->meta.encoded_bytes = raw_bytes;
        ss->data = raw_pixels;
    }

    ss->offset = 0u;
    ss->meta_pending = 1u;
    ss->eof_pending = 1u;
    ss->active = 1u;
    return 1;
}

void qul_mux_scheduler_init(struct qul_mux_scheduler *sched,
                            QulArena *arena,
                            struct qul_snap_streamer *snap)
{
    if (!sched) return;
    sched->arena = arena;
    sched->snap = snap;
    for (size_t i = 0; i < 256u; ++i)
        sched->seq[i] = 0u;
    sched->ctrl_head = 0u;
    sched->ctrl_tail = 0u;
    sched->ctrl_count = 0u;
    sched->fw_eof_sent = 0u;
    sched->snap_bytes_quota_per_step = 32768u;
}

int qul_mux_enqueue_ctrl(struct qul_mux_scheduler *sched,
                         uint8_t channel, uint8_t flags,
                         const void *data, uint16_t len)
{
    if (!sched || sched->ctrl_count >= QUL_MUX_CTRL_SLOTS ||
        len > QUL_MUX_CTRL_MAX_BYTES)
        return 0;

    struct qul_mux_ctrl_msg *slot = &sched->ctrl_q[sched->ctrl_tail];
    slot->channel = channel;
    slot->flags = flags;
    slot->len = len;
    if (len > 0u && data)
        copy_mem(slot->data, (const uint8_t *)data, len);

    sched->ctrl_tail = (uint8_t)((sched->ctrl_tail + 1u) % QUL_MUX_CTRL_SLOTS);
    sched->ctrl_count++;
    return 1;
}

static size_t emit_frame(struct qul_mux_scheduler *sched,
                         qul_tx_sink_fn sink, void *sink_cookie,
                         uint8_t channel, uint8_t flags,
                         const void *payload, uint32_t len,
                         size_t *budget)
{
    uint8_t frame[QUL_WIRE_HEADER_BYTES + QUL_SNAP_CHUNK_BYTES];
    if (len > QUL_SNAP_CHUNK_BYTES)
        return 0u;
    size_t wire_len = (size_t)QUL_WIRE_HEADER_BYTES + len;
    if (wire_len > *budget)
        return 0u;

    uint16_t seq = ++sched->seq[channel];
    size_t built = qul_mux_encode_frame(frame, sizeof(frame), channel, flags, seq, payload, len);
    if (!built) return 0u;

    size_t sent = sink(sink_cookie, frame, built);
    if (sent != built)
        return 0u;
    *budget -= built;
    return built;
}

static size_t pump_log_stream(struct qul_mux_scheduler *sched,
                              uint32_t stream_idx, uint8_t channel,
                              qul_tx_sink_fn sink, void *sink_cookie,
                              size_t *budget, size_t max_chunk)
{
    if (!sched->arena || !sched->arena->streams[stream_idx] || *budget <= QUL_WIRE_HEADER_BYTES)
        return 0u;

    size_t sent_total = 0u;
    QulLogStreamHeader *hdr = sched->arena->streams[stream_idx];
    const uint8_t *buf = sched->arena->payloads[stream_idx];

    while (*budget > QUL_WIRE_HEADER_BYTES) {
        size_t max_payload = *budget - QUL_WIRE_HEADER_BYTES;
        if (max_payload > max_chunk) max_payload = max_chunk;
        const uint8_t *slice = NULL;
        size_t avail = qul_ring_peek_slice(hdr, buf, &slice, max_payload);
        if (avail == 0u)
            break;
        size_t n = emit_frame(sched, sink, sink_cookie, channel, 0u, slice, (uint32_t)avail, budget);
        if (n == 0u)
            break;
        qul_ring_consume(hdr, avail);
        sent_total += n;
    }
    return sent_total;
}

static void pack_snap_meta(uint8_t out[28], const struct qul_snap_meta *m)
{
    qul_put_le32(out + 0, m->frame_id);
    qul_put_le32(out + 4, m->width);
    qul_put_le32(out + 8, m->height);
    qul_put_le32(out + 12, m->raw_bytes);
    qul_put_le32(out + 16, m->encoded_bytes);
    qul_put_le32(out + 20, m->raw_crc32c);
    out[24] = m->pixel_fmt;
    out[25] = m->encoding;
    qul_put_le16(out + 26, m->reserved);
}

size_t qul_mux_scheduler_step(struct qul_mux_scheduler *sched,
                              qul_tx_sink_fn sink, void *sink_cookie,
                              size_t tx_budget)
{
    size_t total = 0u;
    size_t budget = tx_budget;

    if (!sched || !sink || budget <= QUL_WIRE_HEADER_BYTES)
        return 0u;

    /* 1. Highest priority: control replies and handoff notices */
    while (sched->ctrl_count > 0u) {
        struct qul_mux_ctrl_msg *m = &sched->ctrl_q[sched->ctrl_head];
        size_t n = emit_frame(sched, sink, sink_cookie, m->channel, m->flags,
                              m->data, m->len, &budget);
        if (n == 0u)
            return total;
        total += n;
        sched->ctrl_head = (uint8_t)((sched->ctrl_head + 1u) % QUL_MUX_CTRL_SLOTS);
        sched->ctrl_count--;
    }

    /* 2. Firmware log replay (once, marking arena->hdr->fw_exported = 1) */
    if (sched->arena && sched->arena->hdr && !sched->fw_eof_sent) {
        total += pump_log_stream(sched, QUL_STREAM_FW, QUL_CH_FW_LOG,
                                 sink, sink_cookie, &budget, 4096u);
        if (qul_ring_available(sched->arena->streams[QUL_STREAM_FW]) == 0u &&
            budget >= QUL_WIRE_HEADER_BYTES) {
            if (emit_frame(sched, sink, sink_cookie, QUL_CH_FW_LOG, QUL_FLAG_EOF,
                           NULL, 0u, &budget) > 0u) {
                total += QUL_WIRE_HEADER_BYTES;
                sched->fw_eof_sent = 1u;
                sched->arena->hdr->fw_exported = 1u;
            }
        }
    }

    /* 3. Kernel log stream */
    total += pump_log_stream(sched, QUL_STREAM_KERN, QUL_CH_KERN_LOG,
                             sink, sink_cookie, &budget, 4096u);

    /* 4. iOS userland log stream */
    total += pump_log_stream(sched, QUL_STREAM_IOS, QUL_CH_IOS_LOG,
                             sink, sink_cookie, &budget, 4096u);

    /* 5. Bulk binary snapshot data, bounded per step so logs never starve */
    if (sched->snap && sched->snap->active) {
        struct qul_snap_streamer *ss = sched->snap;
        size_t snap_budget = sched->snap_bytes_quota_per_step;
        if (snap_budget > budget) snap_budget = budget;

        if (ss->meta_pending && snap_budget >= QUL_WIRE_HEADER_BYTES + 28u) {
            uint8_t meta_wire[28];
            pack_snap_meta(meta_wire, &ss->meta);
            size_t n = emit_frame(sched, sink, sink_cookie, QUL_CH_SNAP_META,
                                  ss->meta.encoding == QUL_SNAP_ENC_LZ4 ? QUL_FLAG_COMPRESSED : 0u,
                                  meta_wire, sizeof(meta_wire), &snap_budget);
            if (n > 0u) {
                budget -= n;
                total += n;
                ss->meta_pending = 0u;
            }
        }

        while (!ss->meta_pending && ss->offset < ss->meta.encoded_bytes &&
               snap_budget > QUL_WIRE_HEADER_BYTES) {
            size_t rem = ss->meta.encoded_bytes - ss->offset;
            size_t max_pay = snap_budget - QUL_WIRE_HEADER_BYTES;
            if (max_pay > QUL_SNAP_CHUNK_BYTES) max_pay = QUL_SNAP_CHUNK_BYTES;
            size_t chunk = rem < max_pay ? rem : max_pay;
            uint8_t flg = (ss->meta.encoding == QUL_SNAP_ENC_LZ4 ? QUL_FLAG_COMPRESSED : 0u);
            if (ss->offset + chunk == ss->meta.encoded_bytes)
                flg |= QUL_FLAG_EOF;
            size_t n = emit_frame(sched, sink, sink_cookie, QUL_CH_SNAP_DATA, flg,
                                  ss->data + ss->offset, (uint32_t)chunk, &snap_budget);
            if (n == 0u)
                break;
            budget -= n;
            total += n;
            ss->offset += (uint32_t)chunk;
        }

        if (!ss->meta_pending && ss->offset >= ss->meta.encoded_bytes) {
            ss->eof_pending = 0u;
            ss->active = 0u;
        }
    }

    return total;
}
