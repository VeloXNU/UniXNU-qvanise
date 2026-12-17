/* SPDX-License-Identifier: MIT */
#include "QulNt01Bridge.h"
#include "qul_lz4.h"
#include "qul_mux.h"

#define LINE_BUF_CAP      512u
#define DEDUP_RING_SLOTS  16u
#define TX_CHUNK_MAX      4096u
#define RX_MAX_PAYLOAD    256u
#define BRIDGE_CTRL_SLOTS 8u
#define BRIDGE_CTRL_MAX   64u
#define SNAP_STEP_LIMIT   3u

struct bridge_ctrl_msg {
    uint8_t channel;
    uint8_t flags;
    uint16_t len;
    uint8_t data[BRIDGE_CTRL_MAX];
};

extern void nt01_host_reboot_trigger(void) __attribute__((weak_import));
extern void nt01_host_handoff_ios_trigger(void) __attribute__((weak_import));

struct qul_bridge_runtime {
    QulArena arena;
    struct qul_bridge_ops ops;
    int ops_ready;
    volatile int reboot_pending;
    volatile int handoff_ios_pending;

    char putc_line[LINE_BUF_CAP];
    size_t putc_len;
    volatile uint32_t putc_lock;

    char cons_line[LINE_BUF_CAP];
    size_t cons_len;
    volatile uint32_t cons_lock;

    uint64_t dedup_hashes[DEDUP_RING_SLOTS];
    uint32_t dedup_idx;
    volatile uint32_t dedup_lock;
    volatile uint32_t stream_lock[QUL_STREAM_COUNT];

    uint16_t seq[256];
    uint8_t fw_eof_sent;
    uint8_t tx_scratch[QUL_WIRE_HEADER_BYTES + TX_CHUNK_MAX];
    volatile uint32_t tx_ctrl_lock;

    struct bridge_ctrl_msg ctrl_q[BRIDGE_CTRL_SLOTS];
    uint8_t ctrl_head;
    uint8_t ctrl_tail;
    uint8_t ctrl_count;

    struct {
        uint8_t active;
        uint8_t meta_pending;
        struct qul_snap_meta meta;
        uint8_t *buf;
        size_t buf_cap;
        uint32_t offset;
        uint8_t *deferred_free_ptr;
        size_t deferred_free_cap;
    } snap;
    uint32_t snap_next_id;

    struct {
        uint8_t state;
        uint32_t magic_shift;
        uint8_t hdr_buf[QUL_WIRE_HEADER_BYTES];
        size_t hdr_pos;
        struct qul_wire_header cur;
        uint8_t payload[RX_MAX_PAYLOAD];
        size_t payload_pos;
        uint32_t generation;
    } rx;
};

static struct qul_bridge_runtime *g_rt = NULL;

static inline uint64_t irq_save_disable(void)
{
#if defined(KERNEL) && defined(__aarch64__)
    uint64_t flags;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #7" : "=r"(flags) :: "memory");
    return flags;
#else
    return 0u;
#endif
}

static inline void irq_restore(uint64_t flags)
{
#if defined(KERNEL) && defined(__aarch64__)
    __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
#else
    (void)flags;
#endif
}

static int spin_try_lock(volatile uint32_t *lk)
{
    uint32_t spins = 8192u;
    while (spins--) {
        if (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) == 0u)
            return 1;
    }
    return 0;
}

static void spin_unlock(volatile uint32_t *lk)
{
    __atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
}

static void zero_bytes(void *ptr, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (n--)
        *p++ = 0u;
}

static uint64_t fnv1a_line(const char *p, size_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint8_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void strip_ts_prefix(const char *line, size_t len, const char **out_p, size_t *out_len)
{
    if (len > 4u && line[0] == '[') {
        size_t i = 1u;
        while (i < len && i < 24u && line[i] != ']')
            ++i;
        if (i < len && line[i] == ']') {
            ++i;
            if (i < len && line[i] == ':')
                ++i;
            while (i < len && line[i] == ' ')
                ++i;
            if (i < len) {
                *out_p = line + i;
                *out_len = len - i;
                return;
            }
        }
    }
    *out_p = line;
    *out_len = len;
}

static int substr_at(const char *hay, size_t hay_len, const char *needle)
{
    size_t nlen = 0u;
    while (needle[nlen]) ++nlen;
    if (!nlen || nlen > hay_len) return 0;
    for (size_t i = 0u; i + nlen <= hay_len; ++i) {
        size_t j = 0u;
        while (j < nlen && hay[i + j] == needle[j]) ++j;
        if (j == nlen) return 1;
    }
    return 0;
}

static int starts_with(const char *s, size_t len, const char *pfx)
{
    size_t i = 0u;
    while (pfx[i]) {
        if (i >= len || s[i] != pfx[i]) return 0;
        ++i;
    }
    return 1;
}

static void record_kernel_hash(struct qul_bridge_runtime *rt, const char *line, size_t len)
{
    const char *p = NULL;
    size_t plen = 0u;
    strip_ts_prefix(line, len, &p, &plen);
    if (!plen) return;
    uint64_t h = fnv1a_line(p, plen);
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->dedup_lock)) {
        rt->dedup_hashes[rt->dedup_idx] = h;
        rt->dedup_idx = (rt->dedup_idx + 1u) % DEDUP_RING_SLOTS;
        spin_unlock(&rt->dedup_lock);
    }
    irq_restore(flags);
}

static int check_and_consume_dup(struct qul_bridge_runtime *rt, const char *line, size_t len)
{
    const char *p = NULL;
    size_t plen = 0u;
    strip_ts_prefix(line, len, &p, &plen);
    if (!plen) return 0;
    uint64_t h = fnv1a_line(p, plen);
    int matched = 0;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->dedup_lock)) {
        for (size_t i = 0u; i < DEDUP_RING_SLOTS; ++i) {
            if (rt->dedup_hashes[i] == h) {
                rt->dedup_hashes[i] = 0u;
                matched = 1;
                break;
            }
        }
        spin_unlock(&rt->dedup_lock);
    }
    irq_restore(flags);
    return matched;
}

static int line_is_ios_userspace(const char *line, size_t len)
{
    if (!line || !len) return 0;
    if (line[0] == '[') return 0;
    if (substr_at(line, len, "com.apple.xpc.launchd|")) return 1;
    if (substr_at(line, len, "<Notice>:") || substr_at(line, len, "<Error>:") ||
        substr_at(line, len, "<Warning>:") || substr_at(line, len, "<Fault>:") ||
        substr_at(line, len, "<Default>:"))
        return 1;
    if (starts_with(line, len, "launchd[") || starts_with(line, len, "SpringBoard[") ||
        starts_with(line, len, "backboardd[") || starts_with(line, len, "xpcproxy["))
        return 1;
    if (starts_with(line, len, "NT01_") || starts_with(line, len, "ICL ") ||
        starts_with(line, len, "BAT ") || starts_with(line, len, "so_gencnt:") ||
        starts_with(line, len, "rtt:") || starts_with(line, len, "tcp_") ||
        starts_with(line, len, "OSKext") || starts_with(line, len, "Registering:") ||
        starts_with(line, len, "IOSurface") || starts_with(line, len, "apfs_") ||
        starts_with(line, len, "shared_region:") || starts_with(line, len, "load_init_program:") ||
        starts_with(line, len, "wifi:") || starts_with(line, len, "Setting up "))
        return 0;
    return 0;
}

static size_t write_stream_line(struct qul_bridge_runtime *rt, uint32_t stream_idx,
                                const char *line, size_t len)
{
    if (!rt || !rt->arena.streams[stream_idx] || !line || !len)
        return 0u;
    uint8_t out[LINE_BUF_CAP + 1u];
    size_t n = len > LINE_BUF_CAP ? LINE_BUF_CAP : len;
    while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r'))
        --n;
    if (!n) return 0u;
    for (size_t i = 0u; i < n; ++i)
        out[i] = (uint8_t)line[i];
    out[n++] = (uint8_t)'\n';
    size_t written = 0u;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->stream_lock[stream_idx])) {
        written = qul_ring_write_atomic(rt->arena.streams[stream_idx],
                                        rt->arena.payloads[stream_idx],
                                        out, n);
        spin_unlock(&rt->stream_lock[stream_idx]);
    }
    irq_restore(flags);
    return written;
}

void qul_bridge_enqueue_putc(char c)
{
    if (c == '\r') return;
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;

    char commit_buf[LINE_BUF_CAP];
    size_t commit_len = 0u;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->putc_lock)) {
        if (c == '\n') {
            commit_len = rt->putc_len;
            for (size_t i = 0u; i < commit_len; ++i)
                commit_buf[i] = rt->putc_line[i];
            rt->putc_len = 0u;
        } else {
            if (rt->putc_len < LINE_BUF_CAP)
                rt->putc_line[rt->putc_len++] = c;
            if (rt->putc_len == LINE_BUF_CAP) {
                commit_len = rt->putc_len;
                for (size_t i = 0u; i < commit_len; ++i)
                    commit_buf[i] = rt->putc_line[i];
                rt->putc_len = 0u;
            }
        }
        spin_unlock(&rt->putc_lock);
    }
    irq_restore(flags);

    if (commit_len > 0u) {
        record_kernel_hash(rt, commit_buf, commit_len);
        (void)write_stream_line(rt, QUL_STREAM_KERN, commit_buf, commit_len);
    }
}

int qul_bridge_init(void *arena_va, uint32_t arena_bytes, const struct qul_bridge_ops *ops)
{
    if (!arena_va || arena_bytes < sizeof(QulSharedArenaHeader) || !ops || !ops->alloc_mem)
        return 0;

    if (__atomic_load_n(&g_rt, __ATOMIC_ACQUIRE) != NULL)
        return 1;

    struct qul_bridge_runtime *rt = (struct qul_bridge_runtime *)ops->alloc_mem(
        ops->cookie, sizeof(struct qul_bridge_runtime));
    if (!rt)
        return 0;

    zero_bytes(rt, sizeof(*rt));
    rt->ops = *ops;
    rt->ops_ready = 1;

    if (!qul_arena_attach(&rt->arena, arena_va, arena_bytes)) {
        if (!qul_arena_init(&rt->arena, arena_va, arena_bytes, 0u,
                            0x10000u, 0x60000u, 0x40000u)) {
            if (ops->free_mem)
                ops->free_mem(ops->cookie, rt, sizeof(*rt));
            return 0;
        }
    }

    rt->rx.state = QUL_DEC_SYNC;
    __atomic_store_n(&g_rt, rt, __ATOMIC_RELEASE);

    static const char banner[] = "QcomUsbLink v1 attached (RAMCON + QUL1 binary mux)";
    (void)qul_bridge_klog_write(banner, sizeof(banner) - 1u);
    return 1;
}

size_t qul_bridge_klog_write(const void *bytes, size_t count)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt || !bytes || !count)
        return 0u;
    const char *s = (const char *)bytes;
    record_kernel_hash(rt, s, count);
    return write_stream_line(rt, QUL_STREAM_KERN, s, count);
}

size_t qul_bridge_console_write(const void *bytes, size_t count)
{
    if (!bytes || !count)
        return 0u;
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt)
        return 0u;

    const char *s = (const char *)bytes;
    for (size_t i = 0u; i < count; ++i) {
        char c = s[i];
        if (c == '\r') continue;

        char commit_buf[LINE_BUF_CAP];
        size_t commit_len = 0u;
        uint64_t flags = irq_save_disable();
        if (spin_try_lock(&rt->cons_lock)) {
            if (c == '\n') {
                commit_len = rt->cons_len;
                for (size_t j = 0u; j < commit_len; ++j)
                    commit_buf[j] = rt->cons_line[j];
                rt->cons_len = 0u;
            } else {
                if (rt->cons_len < LINE_BUF_CAP)
                    rt->cons_line[rt->cons_len++] = c;
                if (rt->cons_len == LINE_BUF_CAP) {
                    commit_len = rt->cons_len;
                    for (size_t j = 0u; j < commit_len; ++j)
                        commit_buf[j] = rt->cons_line[j];
                    rt->cons_len = 0u;
                }
            }
            spin_unlock(&rt->cons_lock);
        }
        irq_restore(flags);

        if (commit_len > 0u) {
            if (check_and_consume_dup(rt, commit_buf, commit_len))
                continue;
            uint32_t target = line_is_ios_userspace(commit_buf, commit_len)
                                  ? QUL_STREAM_IOS
                                  : QUL_STREAM_KERN;
            (void)write_stream_line(rt, target, commit_buf, commit_len);
        }
    }
    return count;
}

static int queue_wire_msg(struct qul_bridge_runtime *rt, uint8_t channel,
                          uint8_t msg_flags, const void *payload, uint16_t len)
{
    int ok = 0;
    if (!payload || len > BRIDGE_CTRL_MAX)
        return 0;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->tx_ctrl_lock)) {
        if (rt->ctrl_count < BRIDGE_CTRL_SLOTS) {
            struct bridge_ctrl_msg *m = &rt->ctrl_q[rt->ctrl_tail];
            m->channel = channel;
            m->flags = msg_flags;
            m->len = len;
            for (uint16_t i = 0u; i < len; ++i)
                m->data[i] = ((const uint8_t *)payload)[i];
            rt->ctrl_tail = (uint8_t)((rt->ctrl_tail + 1u) % BRIDGE_CTRL_SLOTS);
            rt->ctrl_count++;
            ok = 1;
        }
        spin_unlock(&rt->tx_ctrl_lock);
    }
    irq_restore(flags);
    return ok;
}

static int queue_ctrl_rsp(struct qul_bridge_runtime *rt, uint16_t opcode,
                          uint16_t status, uint32_t seq, uint32_t value)
{
    uint8_t buf[12];
    qul_put_le16(buf + 0, opcode);
    qul_put_le16(buf + 2, status);
    qul_put_le32(buf + 4, seq);
    qul_put_le32(buf + 8, value);
    return queue_wire_msg(rt, QUL_CH_CTRL_RSP, 0u, buf, sizeof(buf));
}

static void schedule_snap_release_locked(struct qul_bridge_runtime *rt)
{
    if (rt->snap.buf && !rt->snap.deferred_free_ptr) {
        rt->snap.deferred_free_ptr = rt->snap.buf;
        rt->snap.deferred_free_cap = rt->snap.buf_cap;
    }
    rt->snap.buf = NULL;
    rt->snap.buf_cap = 0u;
    rt->snap.offset = 0u;
    rt->snap.meta_pending = 0u;
    __atomic_store_n(&rt->snap.active, 0u, __ATOMIC_RELEASE);
}

void qul_bridge_service_deferred(void)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;

    uint8_t *ptr = NULL;
    size_t cap = 0u;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->tx_ctrl_lock)) {
        ptr = rt->snap.deferred_free_ptr;
        cap = rt->snap.deferred_free_cap;
        rt->snap.deferred_free_ptr = NULL;
        rt->snap.deferred_free_cap = 0u;
        spin_unlock(&rt->tx_ctrl_lock);
    }
    irq_restore(flags);
    if (ptr && rt->ops_ready && rt->ops.free_mem)
        rt->ops.free_mem(rt->ops.cookie, ptr, cap);

    if (__atomic_exchange_n(&rt->reboot_pending, 0, __ATOMIC_ACQ_REL)) {
        if (&nt01_host_reboot_trigger)
            nt01_host_reboot_trigger();
    }
    if (__atomic_exchange_n(&rt->handoff_ios_pending, 0, __ATOMIC_ACQ_REL)) {
        if (&nt01_host_handoff_ios_trigger)
            nt01_host_handoff_ios_trigger();
    }
}

static void handle_ctrl_req(struct qul_bridge_runtime *rt, const uint8_t *payload, size_t len)
{
    if (!payload || len < 12u)
        return;
    qul_bridge_service_deferred();

    uint16_t opcode = qul_get_le16(payload + 0);
    uint32_t req_seq = qul_get_le32(payload + 4);
    uint32_t arg1 = qul_get_le32(payload + 8);
    const uint8_t *extra = payload + 12u;
    size_t extra_len = len - 12u;

    switch (opcode) {
    case QUL_CTRL_HELLO:
    case QUL_CTRL_PING:
        (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, UINT32_C(0x51554c31));
        break;

    case QUL_CTRL_SNAP_REQ: {
        if (__atomic_load_n(&rt->snap.active, __ATOMIC_ACQUIRE) || rt->snap.deferred_free_ptr) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BUSY, req_seq, 0u);
            break;
        }
        if (!rt->ops_ready || !rt->ops.snap_acquire_raw || !rt->ops.snap_release ||
            !rt->ops.alloc_mem || !rt->ops.free_mem) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_UNSUP, req_seq, 0u);
            break;
        }
        uint32_t scale = (arg1 == 1u || arg1 == 2u) ? arg1 : 2u;
        if (extra_len >= 4u) {
            uint32_t s2 = qul_get_le32(extra);
            if (s2 == 1u || s2 == 2u) scale = s2;
        }
        uint32_t w = 0u, h = 0u, raw_bytes = 0u;
        const uint8_t *raw_data = NULL;
        int rc = rt->ops.snap_acquire_raw(rt->ops.cookie, scale, &w, &h, &raw_bytes, &raw_data);
        if (rc != 1 || !raw_data || !raw_bytes || !w || !h) {
            (void)queue_ctrl_rsp(rt, opcode, rc == -3 ? QUL_STATUS_ERR_BUSY : QUL_STATUS_ERR_IO,
                                 req_seq, (uint32_t)rc);
            break;
        }
        uint32_t raw_crc = qul_crc32c(0u, raw_data, raw_bytes);
        size_t comp_cap = qul_lz4_compress_bound(raw_bytes);
        uint8_t *tx_buf = (uint8_t *)rt->ops.alloc_mem(rt->ops.cookie, comp_cap);
        struct qul_lz4_scratch *scratch = (struct qul_lz4_scratch *)rt->ops.alloc_mem(
            rt->ops.cookie, sizeof(struct qul_lz4_scratch));

        size_t encoded_bytes = 0u;
        uint8_t encoding = QUL_SNAP_ENC_RAW;
        if (tx_buf && scratch) {
            size_t lz4_len = qul_lz4_compress(raw_data, raw_bytes, tx_buf, comp_cap, scratch);
            if (lz4_len > 0u && lz4_len < raw_bytes) {
                encoding = QUL_SNAP_ENC_LZ4;
                encoded_bytes = lz4_len;
            }
        }
        if (scratch)
            rt->ops.free_mem(rt->ops.cookie, scratch, sizeof(struct qul_lz4_scratch));

        if (!encoded_bytes) {
            if (!tx_buf) {
                rt->ops.snap_release(rt->ops.cookie);
                (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_IO, req_seq, 0u);
                break;
            }
            for (size_t i = 0u; i < raw_bytes; ++i)
                tx_buf[i] = raw_data[i];
            encoding = QUL_SNAP_ENC_RAW;
            encoded_bytes = raw_bytes;
        }
        rt->ops.snap_release(rt->ops.cookie);

        uint32_t fid = ++rt->snap_next_id;
        if (!fid) fid = ++rt->snap_next_id;

        uint64_t flags = irq_save_disable();
        int armed = 0;
        if (spin_try_lock(&rt->tx_ctrl_lock)) {
            if (!rt->snap.active && !rt->snap.buf) {
                rt->snap.meta.frame_id = fid;
                rt->snap.meta.width = w;
                rt->snap.meta.height = h;
                rt->snap.meta.raw_bytes = raw_bytes;
                rt->snap.meta.encoded_bytes = (uint32_t)encoded_bytes;
                rt->snap.meta.raw_crc32c = raw_crc;
                rt->snap.meta.pixel_fmt = QUL_PIX_RGB24;
                rt->snap.meta.encoding = encoding;
                rt->snap.meta.reserved = 0u;
                rt->snap.buf = tx_buf;
                rt->snap.buf_cap = comp_cap;
                rt->snap.offset = 0u;
                rt->snap.meta_pending = 1u;
                __atomic_store_n(&rt->snap.active, 1u, __ATOMIC_RELEASE);
                armed = 1;
            }
            spin_unlock(&rt->tx_ctrl_lock);
        }
        irq_restore(flags);

        if (armed) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, fid);
        } else {
            rt->ops.free_mem(rt->ops.cookie, tx_buf, comp_cap);
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BUSY, req_seq, 0u);
        }
        break;
    }

    case QUL_CTRL_PHASE: {
        if (!rt->ops_ready || !rt->ops.phase_reserve || !rt->ops.phase_finish) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_UNSUP, req_seq, 0u);
            break;
        }
        if (extra_len == 0u || extra_len >= 24u) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BAD_ARG, req_seq, 0u);
            break;
        }
        char name[24];
        size_t n = 0u;
        for (; n < extra_len; ++n) {
            uint8_t ch = extra[n];
            if (ch == 0u) break;
            if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
                (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BAD_ARG, req_seq, 0u);
                return;
            }
            name[n] = (char)ch;
        }
        if (n == 0u) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BAD_ARG, req_seq, 0u);
            break;
        }
        name[n] = '\0';
        int res = rt->ops.phase_reserve(rt->ops.cookie, name);
        if (res > 0) {
            rt->ops.phase_finish(rt->ops.cookie, 1);
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, 1u);
        } else {
            (void)queue_ctrl_rsp(rt, opcode, res < 0 ? QUL_STATUS_ERR_UNSUP : QUL_STATUS_ERR_BUSY,
                                 req_seq, 0u);
        }
        break;
    }

    case QUL_CTRL_TOUCH_CMD: {
        if (!rt->ops_ready || !rt->ops.touch_reserve || !rt->ops.touch_finish) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_UNSUP, req_seq, 0u);
            break;
        }
        if (extra_len < 10u) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BAD_ARG, req_seq, 0u);
            break;
        }
        uint16_t x0 = qul_get_le16(extra + 0);
        uint16_t y0 = qul_get_le16(extra + 2);
        uint16_t x1 = qul_get_le16(extra + 4);
        uint16_t y1 = qul_get_le16(extra + 6);
        uint16_t frames = qul_get_le16(extra + 8);
        if (x0 >= 30480u || x1 >= 30480u || y0 >= 20320u || y1 >= 20320u ||
            frames == 0u || frames > 120u) {
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_BAD_ARG, req_seq, 0u);
            break;
        }
        int res = rt->ops.touch_reserve(rt->ops.cookie, x0, y0, x1, y1, frames);
        if (res > 0) {
            rt->ops.touch_finish(rt->ops.cookie, 1);
            (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, 1u);
        } else {
            (void)queue_ctrl_rsp(rt, opcode, res < 0 ? QUL_STATUS_ERR_UNSUP : QUL_STATUS_ERR_BUSY,
                                 req_seq, 0u);
        }
        break;
    }

    case QUL_CTRL_HANDOFF_IOS: {
        uint8_t notice[16];
        qul_put_le32(notice + 0, 2u); /* QUL_MODE_IOS */
        qul_put_le32(notice + 4, arg1 ? arg1 : 1u);
        qul_put_le32(notice + 8, 0x05acu);
        qul_put_le32(notice + 12, 0x12abu);
        (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, 1u);
        (void)queue_wire_msg(rt, QUL_CH_HANDOFF, (uint8_t)(QUL_FLAG_URGENT | QUL_FLAG_EOF),
                             notice, sizeof(notice));
        __atomic_store_n(&rt->handoff_ios_pending, 1, __ATOMIC_RELEASE);
        break;
    }

    case QUL_CTRL_REBOOT:
        (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_OK, req_seq, 1u);
        __atomic_store_n(&rt->reboot_pending, 1, __ATOMIC_RELEASE);
        break;

    default:
        (void)queue_ctrl_rsp(rt, opcode, QUL_STATUS_ERR_UNSUP, req_seq, 0u);
        break;
    }
}

void qul_bridge_rx_feed(const uint8_t *data, size_t len, uint32_t generation)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;

    if (generation != rt->rx.generation) {
        rt->rx.generation = generation;
        rt->rx.state = QUL_DEC_SYNC;
        rt->rx.magic_shift = 0u;
        rt->rx.hdr_pos = 0u;
        rt->rx.payload_pos = 0u;
        qul_bridge_cancel_snap();
        qul_bridge_service_deferred();
    }
    if (!data || !len)
        return;

    for (size_t i = 0u; i < len; ++i) {
        uint8_t b = data[i];
        if (rt->rx.state == QUL_DEC_SYNC) {
            rt->rx.magic_shift = (rt->rx.magic_shift >> 8) | ((uint32_t)b << 24);
            if (rt->rx.magic_shift == QUL_WIRE_MAGIC) {
                qul_put_le32(rt->rx.hdr_buf, QUL_WIRE_MAGIC);
                rt->rx.hdr_pos = 4u;
                rt->rx.state = QUL_DEC_HEADER;
            }
        } else if (rt->rx.state == QUL_DEC_HEADER) {
            rt->rx.hdr_buf[rt->rx.hdr_pos++] = b;
            if (rt->rx.hdr_pos == QUL_WIRE_HEADER_BYTES) {
                qul_unpack_wire_header(rt->rx.hdr_buf, &rt->rx.cur);
                if (rt->rx.cur.length > RX_MAX_PAYLOAD || rt->rx.cur.length == 0u) {
                    rt->rx.state = QUL_DEC_SYNC;
                    rt->rx.magic_shift = 0u;
                } else {
                    rt->rx.payload_pos = 0u;
                    rt->rx.state = QUL_DEC_PAYLOAD;
                }
            }
        } else {
            rt->rx.payload[rt->rx.payload_pos++] = b;
            if (rt->rx.payload_pos == rt->rx.cur.length) {
                uint32_t actual = qul_crc32c(0u, rt->rx.payload, rt->rx.cur.length);
                if (actual == rt->rx.cur.crc32c && rt->rx.cur.channel == QUL_CH_CTRL_REQ)
                    handle_ctrl_req(rt, rt->rx.payload, rt->rx.cur.length);
                rt->rx.state = QUL_DEC_SYNC;
                rt->rx.magic_shift = 0u;
            }
        }
    }
}

static size_t emit_wire(struct qul_bridge_runtime *rt,
                        qul_bridge_tx_avail_fn tx_avail,
                        qul_bridge_tx_queue_fn tx_queue, void *ctx,
                        uint8_t channel, uint8_t flags,
                        const void *payload, uint32_t len)
{
    if (len > TX_CHUNK_MAX)
        return 0u;
    size_t avail = tx_avail(ctx);
    size_t wire_len = (size_t)QUL_WIRE_HEADER_BYTES + len;
    if (avail < wire_len)
        return 0u;
    uint16_t seq = ++rt->seq[channel];
    size_t built = qul_mux_encode_frame(rt->tx_scratch, sizeof(rt->tx_scratch),
                                        channel, flags, seq, payload, len);
    if (built != wire_len)
        return 0u;
    return tx_queue(ctx, rt->tx_scratch, built) == built ? built : 0u;
}

static size_t pump_ring(struct qul_bridge_runtime *rt, uint32_t stream_idx, uint8_t channel,
                        qul_bridge_tx_avail_fn tx_avail,
                        qul_bridge_tx_queue_fn tx_queue, void *ctx,
                        size_t max_frames)
{
    if (!rt->arena.streams[stream_idx])
        return 0u;
    QulLogStreamHeader *hdr = rt->arena.streams[stream_idx];
    const uint8_t *buf = rt->arena.payloads[stream_idx];
    size_t sent_total = 0u;

    for (size_t f = 0u; f < max_frames; ++f) {
        size_t avail = tx_avail(ctx);
        if (avail <= QUL_WIRE_HEADER_BYTES)
            break;
        size_t max_pay = avail - QUL_WIRE_HEADER_BYTES;
        if (max_pay > 1024u) max_pay = 1024u;
        size_t w = 0u;
        uint64_t flags = irq_save_disable();
        if (spin_try_lock(&rt->stream_lock[stream_idx])) {
            const uint8_t *slice = NULL;
            size_t n = qul_ring_peek_slice(hdr, buf, &slice, max_pay);
            if (n > 0u) {
                w = emit_wire(rt, tx_avail, tx_queue, ctx, channel, 0u, slice, (uint32_t)n);
                if (w > 0u)
                    qul_ring_consume(hdr, n);
            }
            spin_unlock(&rt->stream_lock[stream_idx]);
        }
        irq_restore(flags);
        if (w == 0u)
            break;
        sent_total += w;
    }
    return sent_total;
}

size_t qul_bridge_tx_pump(qul_bridge_tx_avail_fn tx_avail,
                          qul_bridge_tx_queue_fn tx_queue,
                          void *ctx)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt || !tx_avail || !tx_queue)
        return 0u;

    size_t total = 0u;

    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->tx_ctrl_lock)) {
        while (rt->ctrl_count > 0u) {
            struct bridge_ctrl_msg *m = &rt->ctrl_q[rt->ctrl_head];
            size_t w = emit_wire(rt, tx_avail, tx_queue, ctx, m->channel, m->flags, m->data, m->len);
            if (w == 0u)
                break;
            total += w;
            rt->ctrl_head = (uint8_t)((rt->ctrl_head + 1u) % BRIDGE_CTRL_SLOTS);
            rt->ctrl_count--;
        }

        if (rt->snap.active && rt->snap.buf) {
            if (rt->snap.meta_pending) {
                uint8_t meta_wire[28];
                qul_put_le32(meta_wire + 0, rt->snap.meta.frame_id);
                qul_put_le32(meta_wire + 4, rt->snap.meta.width);
                qul_put_le32(meta_wire + 8, rt->snap.meta.height);
                qul_put_le32(meta_wire + 12, rt->snap.meta.raw_bytes);
                qul_put_le32(meta_wire + 16, rt->snap.meta.encoded_bytes);
                qul_put_le32(meta_wire + 20, rt->snap.meta.raw_crc32c);
                meta_wire[24] = rt->snap.meta.pixel_fmt;
                meta_wire[25] = rt->snap.meta.encoding;
                qul_put_le16(meta_wire + 26, rt->snap.meta.reserved);
                uint8_t mflg = (rt->snap.meta.encoding == QUL_SNAP_ENC_LZ4) ? QUL_FLAG_COMPRESSED : 0u;
                size_t w = emit_wire(rt, tx_avail, tx_queue, ctx, QUL_CH_SNAP_META, mflg,
                                     meta_wire, sizeof(meta_wire));
                if (w > 0u) {
                    total += w;
                    rt->snap.meta_pending = 0u;
                }
            }
            for (size_t step = 0u; step < SNAP_STEP_LIMIT && !rt->snap.meta_pending &&
                 rt->snap.offset < rt->snap.meta.encoded_bytes; ++step) {
                size_t avail = tx_avail(ctx);
                if (avail <= QUL_WIRE_HEADER_BYTES + 1024u)
                    break;
                size_t max_pay = avail - QUL_WIRE_HEADER_BYTES - 1024u;
                if (max_pay > TX_CHUNK_MAX) max_pay = TX_CHUNK_MAX;
                uint32_t rem = rt->snap.meta.encoded_bytes - rt->snap.offset;
                uint32_t chunk = (uint32_t)(rem < max_pay ? rem : max_pay);
                uint8_t flg = (rt->snap.meta.encoding == QUL_SNAP_ENC_LZ4) ? QUL_FLAG_COMPRESSED : 0u;
                if (rt->snap.offset + chunk == rt->snap.meta.encoded_bytes)
                    flg |= QUL_FLAG_EOF;
                size_t w = emit_wire(rt, tx_avail, tx_queue, ctx, QUL_CH_SNAP_DATA, flg,
                                     rt->snap.buf + rt->snap.offset, chunk);
                if (w == 0u)
                    break;
                total += w;
                rt->snap.offset += chunk;
            }
            if (!rt->snap.meta_pending && rt->snap.offset >= rt->snap.meta.encoded_bytes)
                schedule_snap_release_locked(rt);
        }
        spin_unlock(&rt->tx_ctrl_lock);
    }
    irq_restore(flags);

    if (!rt->fw_eof_sent && rt->arena.hdr) {
        total += pump_ring(rt, QUL_STREAM_FW, QUL_CH_FW_LOG, tx_avail, tx_queue, ctx, 4u);
        if (qul_ring_available(rt->arena.streams[QUL_STREAM_FW]) == 0u &&
            tx_avail(ctx) >= QUL_WIRE_HEADER_BYTES) {
            size_t w = emit_wire(rt, tx_avail, tx_queue, ctx, QUL_CH_FW_LOG, QUL_FLAG_EOF, NULL, 0u);
            if (w > 0u) {
                total += w;
                rt->fw_eof_sent = 1u;
                rt->arena.hdr->fw_exported = 1u;
            }
        }
    }

    total += pump_ring(rt, QUL_STREAM_KERN, QUL_CH_KERN_LOG, tx_avail, tx_queue, ctx, 4u);
    total += pump_ring(rt, QUL_STREAM_IOS, QUL_CH_IOS_LOG, tx_avail, tx_queue, ctx, 4u);
    return total;
}

int qul_bridge_snap_active(void)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return 0;
    return __atomic_load_n(&rt->snap.active, __ATOMIC_ACQUIRE) != 0u;
}

void qul_bridge_cancel_snap(void)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;
    uint64_t flags = irq_save_disable();
    if (spin_try_lock(&rt->tx_ctrl_lock)) {
        if (rt->snap.active || rt->snap.buf)
            schedule_snap_release_locked(rt);
        spin_unlock(&rt->tx_ctrl_lock);
    }
    irq_restore(flags);
}

void qul_bridge_panic_prepare(void)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    if (!rt) return;
    if (rt->putc_len > 0u) {
        (void)write_stream_line(rt, QUL_STREAM_KERN, rt->putc_line, rt->putc_len);
        rt->putc_len = 0u;
    }
    if (rt->cons_len > 0u) {
        uint32_t target = line_is_ios_userspace(rt->cons_line, rt->cons_len)
                              ? QUL_STREAM_IOS
                              : QUL_STREAM_KERN;
        (void)write_stream_line(rt, target, rt->cons_line, rt->cons_len);
        rt->cons_len = 0u;
    }
}

void qul_bridge_stop(void)
{
    qul_bridge_cancel_snap();
    qul_bridge_service_deferred();
}

QulArena *qul_bridge_arena(void)
{
    struct qul_bridge_runtime *rt = __atomic_load_n(&g_rt, __ATOMIC_ACQUIRE);
    return rt ? &rt->arena : NULL;
}
