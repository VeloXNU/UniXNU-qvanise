/* SPDX-License-Identifier: MIT */
#include "QulNt01Kernel.h"
#include "QulNt01Bridge.h"
#include "qul/QulFwLog.h"
#include "qul_lz4.h"
#include "qul_mux.h"
#include "nt01_sm8650.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mock_hw {
    uint32_t gctl;
    uint32_t dcfg;
    uint32_t dctl;
    uint32_t dsts;
    uint32_t gevntsiz;
    uint32_t gevntcount;
    int ios_attached;
};

static uint32_t mock_rd(void *cookie, uint64_t addr)
{
    struct mock_hw *hw = (struct mock_hw *)cookie;
    const struct qul_board_config *cfg = &qul_board_nt01_sm8650;
    if (addr >= cfg->gcc_base && addr < cfg->gcc_base + 0x200000u) {
        uint32_t off = (uint32_t)(addr - cfg->gcc_base);
        return (off == cfg->gcc_gdsc_usb || off == cfg->gcc_gdsc_phy) ? 0x80000000u : 0u;
    }
    if (addr >= cfg->ss_phy_base && addr < cfg->ss_phy_base + 0x2000u)
        return 0u;
    if (addr >= cfg->dwc3_base && addr < cfg->dwc3_base + 0x100000u) {
        uint32_t off = (uint32_t)(addr - cfg->dwc3_base);
        if (off == 0xc110u) return hw->gctl;
        if (off == 0xc120u) return 0x33323030u;
        if (off == 0xc14cu) return (16u << 12) | (8u << 18) | 1u;
        if (off == 0xc408u) return hw->gevntsiz;
        if (off == 0xc40cu) return hw->gevntcount;
        if (off == 0xc700u) return hw->dcfg;
        if (off == 0xc704u) return hw->dctl;
        if (off == 0xc70cu) return hw->dsts;
    }
    return 0u;
}

static void mock_wr(void *cookie, uint64_t addr, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)cookie;
    const struct qul_board_config *cfg = &qul_board_nt01_sm8650;
    if (addr >= cfg->dwc3_base && addr < cfg->dwc3_base + 0x100000u) {
        uint32_t off = (uint32_t)(addr - cfg->dwc3_base);
        if (off == 0xc110u) hw->gctl = val;
        else if (off == 0xc408u) hw->gevntsiz = val;
        else if (off == 0xc700u) hw->dcfg = val;
        else if (off == 0xc704u) {
            hw->dctl = val & ~(1u << 30);
            if (!(val & (1u << 31))) hw->dsts |= (1u << 22);
            else hw->dsts &= ~(1u << 22);
        }
    }
}

static int mock_ios_attach(void *cookie, const struct qul_hal_state *hal)
{
    struct mock_hw *hw = (struct mock_hw *)cookie;
    assert(hal->initialized == 1u);
    hw->ios_attached = 1;
    return 1;
}

/* Mock bridge callbacks & wire capture */
struct bridge_mock {
    uint8_t pixels[320 * 240 * 3];
    uint32_t w;
    uint32_t h;
    int snap_held;
    int allocs_live;
    char last_phase[24];
    uint16_t last_touch[5];
    uint8_t tx_fifo[16384];
    size_t tx_used;
    uint8_t wire_stream[512 * 1024];
    size_t wire_len;
};

static int bm_snap_acq(void *cookie, uint32_t scale, uint32_t *w, uint32_t *h,
                       uint32_t *raw_bytes, const uint8_t **data_out)
{
    (void)scale;
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    assert(!bm->snap_held);
    bm->snap_held = 1;
    *w = bm->w;
    *h = bm->h;
    *raw_bytes = (uint32_t)sizeof(bm->pixels);
    *data_out = bm->pixels;
    return 1;
}

static void bm_snap_rel(void *cookie)
{
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    assert(bm->snap_held);
    bm->snap_held = 0;
}

static void *bm_alloc(void *cookie, size_t bytes)
{
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    bm->allocs_live++;
    return malloc(bytes);
}

static void bm_free(void *cookie, void *ptr, size_t bytes)
{
    (void)bytes;
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    if (ptr) {
        bm->allocs_live--;
        free(ptr);
    }
}

static int bm_touch_res(void *cookie, uint16_t x0, uint16_t y0,
                        uint16_t x1, uint16_t y1, uint16_t frames)
{
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    bm->last_touch[0] = x0;
    bm->last_touch[1] = y0;
    bm->last_touch[2] = x1;
    bm->last_touch[3] = y1;
    bm->last_touch[4] = frames;
    return 1;
}

static void bm_touch_fin(void *cookie, int committed)
{
    (void)cookie;
    assert(committed == 1);
}

static int bm_phase_res(void *cookie, const char *name)
{
    struct bridge_mock *bm = (struct bridge_mock *)cookie;
    strncpy(bm->last_phase, name, sizeof(bm->last_phase) - 1u);
    bm->last_phase[sizeof(bm->last_phase) - 1u] = '\0';
    return 1;
}

static void bm_phase_fin(void *cookie, int committed)
{
    (void)cookie;
    assert(committed == 1);
}

static size_t bm_tx_avail(void *ctx)
{
    struct bridge_mock *bm = (struct bridge_mock *)ctx;
    return sizeof(bm->tx_fifo) - bm->tx_used;
}

static size_t bm_tx_queue(void *ctx, const void *bytes, size_t len)
{
    struct bridge_mock *bm = (struct bridge_mock *)ctx;
    assert(len <= sizeof(bm->tx_fifo) - bm->tx_used);
    memcpy(bm->tx_fifo + bm->tx_used, bytes, len);
    bm->tx_used += len;
    return len;
}

static void bm_drain_to_wire(struct bridge_mock *bm)
{
    if (bm->tx_used > 0u) {
        assert(bm->wire_len + bm->tx_used <= sizeof(bm->wire_stream));
        memcpy(bm->wire_stream + bm->wire_len, bm->tx_fifo, bm->tx_used);
        bm->wire_len += bm->tx_used;
        bm->tx_used = 0u;
    }
}

struct decoded_acc {
    char fw[4096];
    size_t fw_len;
    char kern[16384];
    size_t kern_len;
    char ios[4096];
    size_t ios_len;
    int fw_eof;
    int ping_ok;
    int phase_ok;
    int touch_ok;
    int snap_rsp_ok;
    struct qul_snap_meta snap_meta;
    uint8_t snap_buf[320 * 240 * 3 + 4096];
    size_t snap_len;
    int snap_eof;
};

static void on_wire_frame(void *cookie, const struct qul_wire_header *hdr, const uint8_t *pay)
{
    struct decoded_acc *da = (struct decoded_acc *)cookie;
    if (hdr->channel == QUL_CH_FW_LOG) {
        if (hdr->length) {
            memcpy(da->fw + da->fw_len, pay, hdr->length);
            da->fw_len += hdr->length;
        }
        if (hdr->flags & QUL_FLAG_EOF) da->fw_eof = 1;
    } else if (hdr->channel == QUL_CH_KERN_LOG) {
        memcpy(da->kern + da->kern_len, pay, hdr->length);
        da->kern_len += hdr->length;
    } else if (hdr->channel == QUL_CH_IOS_LOG) {
        memcpy(da->ios + da->ios_len, pay, hdr->length);
        da->ios_len += hdr->length;
    } else if (hdr->channel == QUL_CH_CTRL_RSP && hdr->length >= 12u) {
        uint16_t op = qul_get_le16(pay + 0);
        uint16_t st = qul_get_le16(pay + 2);
        uint32_t seq = qul_get_le32(pay + 4);
        uint32_t val = qul_get_le32(pay + 8);
        assert(st == QUL_STATUS_OK);
        if (op == QUL_CTRL_PING && seq == 1u && val == UINT32_C(0x51554c31)) da->ping_ok = 1;
        if (op == QUL_CTRL_PHASE && seq == 2u) da->phase_ok = 1;
        if (op == QUL_CTRL_TOUCH_CMD && seq == 3u) da->touch_ok = 1;
        if (op == QUL_CTRL_SNAP_REQ && seq == 4u && val >= 1u) da->snap_rsp_ok = 1;
    } else if (hdr->channel == QUL_CH_SNAP_META && hdr->length >= 28u) {
        da->snap_meta.frame_id = qul_get_le32(pay + 0);
        da->snap_meta.width = qul_get_le32(pay + 4);
        da->snap_meta.height = qul_get_le32(pay + 8);
        da->snap_meta.raw_bytes = qul_get_le32(pay + 12);
        da->snap_meta.encoded_bytes = qul_get_le32(pay + 16);
        da->snap_meta.raw_crc32c = qul_get_le32(pay + 20);
        da->snap_meta.pixel_fmt = pay[24];
        da->snap_meta.encoding = pay[25];
    } else if (hdr->channel == QUL_CH_SNAP_DATA) {
        memcpy(da->snap_buf + da->snap_len, pay, hdr->length);
        da->snap_len += hdr->length;
        if (hdr->flags & QUL_FLAG_EOF) da->snap_eof = 1;
    }
}

static void send_ctrl(uint16_t opcode, uint32_t seq, uint32_t arg1,
                      const void *extra, size_t extra_len)
{
    uint8_t pay[128];
    uint8_t wire[160];
    qul_put_le16(pay + 0, opcode);
    qul_put_le16(pay + 2, 0u);
    qul_put_le32(pay + 4, seq);
    qul_put_le32(pay + 8, arg1);
    if (extra && extra_len) memcpy(pay + 12, extra, extra_len);
    size_t n = qul_mux_encode_frame(wire, sizeof(wire), QUL_CH_CTRL_REQ, 0u, (uint16_t)seq,
                                    pay, (uint32_t)(12u + extra_len));
    qul_bridge_rx_feed(wire, n, 1u);
}

static void test_bridge_e2e(void)
{
    /* Pre-init putc must be a safe no-op before heap runtime exists */
    qul_bridge_enqueue_putc('X');

    static uint8_t arena_mem[QUL_NT01_ARENA_SIZE];
    QulFwLog fw;
    assert(qul_fw_log_init(&fw, arena_mem, sizeof(arena_mem), UINT64_C(0x6ba59438),
                           0x10000u, 0x60000u, 0x40000u));
    qul_fw_log_line(&fw, 5u, "[FW +5ms] QulFwLog ready");

    struct bridge_mock *bm = (struct bridge_mock *)calloc(1, sizeof(*bm));
    assert(bm != NULL);
    bm->w = 320u;
    bm->h = 240u;
    for (size_t i = 0u; i < sizeof(bm->pixels); ++i)
        bm->pixels[i] = (uint8_t)((i / 64u) * 17u); /* compressible gradient/bands */

    struct qul_bridge_ops ops = {
        .cookie = bm,
        .snap_acquire_raw = bm_snap_acq,
        .snap_release = bm_snap_rel,
        .alloc_mem = bm_alloc,
        .free_mem = bm_free,
        .touch_reserve = bm_touch_res,
        .touch_finish = bm_touch_fin,
        .phase_reserve = bm_phase_res,
        .phase_finish = bm_phase_fin
    };
    assert(qul_bridge_init(arena_mem, sizeof(arena_mem), &ops) == 1);

    /* 1. Replay simulated early kernel msgbufp lines after init */
    const char *early = "NT01 t=0.000s arm_init ok\n";
    for (const char *p = early; *p; ++p)
        qul_bridge_enqueue_putc(*p);

    /* 2. Test timestamped enqueue_putc + duplicate console_write suppression */
    const char *kline = "[  27.869878]: com.apple.AppleFSCompressionTypeZlib kmod start\n";
    for (const char *p = kline; *p; ++p)
        qul_bridge_enqueue_putc(*p);
    const char *dup = "com.apple.AppleFSCompressionTypeZlib kmod start\r\n";
    qul_bridge_console_write(dup, strlen(dup));

    /* 3. Test userspace launchd -> ios.log routing */
    const char *uline = "com.apple.xpc.launchd|2026-12-07 10:20:00 <Notice>: SpringBoard ready\r\n";
    qul_bridge_console_write(uline, strlen(uline));

    /* 4. Control PING, PHASE, TOUCH, SNAP_REQ */
    send_ctrl(QUL_CTRL_PING, 1u, 0u, NULL, 0u);
    send_ctrl(QUL_CTRL_PHASE, 2u, 0u, "USB_HOME", 8u);
    uint8_t touch_pay[10];
    qul_put_le16(touch_pay + 0, 1000u);
    qul_put_le16(touch_pay + 2, 2000u);
    qul_put_le16(touch_pay + 4, 1000u);
    qul_put_le16(touch_pay + 6, 2000u);
    qul_put_le16(touch_pay + 8, 8u);
    send_ctrl(QUL_CTRL_TOUCH_CMD, 3u, 0u, touch_pay, sizeof(touch_pay));
    send_ctrl(QUL_CTRL_SNAP_REQ, 4u, 2u, NULL, 0u);
    assert(bm->snap_held == 0); /* released immediately after LZ4 compress! */

    /* Pump until everything drains */
    for (int iter = 0; iter < 64; ++iter) {
        (void)qul_bridge_tx_pump(bm_tx_avail, bm_tx_queue, bm);
        bm_drain_to_wire(bm);
        qul_bridge_service_deferred();
        if (!qul_bridge_snap_active()) break;
    }
    assert(!qul_bridge_snap_active());
    assert(bm->allocs_live == 1); /* runtime struct g_rt stays live */
    assert(strcmp(bm->last_phase, "USB_HOME") == 0);
    assert(bm->last_touch[0] == 1000u && bm->last_touch[4] == 8u);

    /* Decode entire QUL1 wire stream */
    struct qul_mux_decoder *dec = (struct qul_mux_decoder *)calloc(1, sizeof(*dec));
    struct decoded_acc *da = (struct decoded_acc *)calloc(1, sizeof(*da));
    qul_mux_decoder_init(dec);
    qul_mux_decoder_feed(dec, bm->wire_stream, bm->wire_len, on_wire_frame, da);

    assert(dec->bad_crc == 0u);
    assert(da->fw_eof == 1);
    assert(strstr(da->fw, "QulFwLog ready") != NULL);
    assert(strstr(da->kern, "NT01 t=0.000s arm_init ok") != NULL);
    assert(strstr(da->kern, "[  27.869878]: com.apple.AppleFSCompressionTypeZlib kmod start") != NULL);
    /* Dedup ensured second un-timestamped copy did not appear separately */
    char *first = strstr(da->kern, "com.apple.AppleFSCompressionTypeZlib kmod start");
    assert(first != NULL);
    assert(strstr(first + 10, "com.apple.AppleFSCompressionTypeZlib kmod start") == NULL);
    assert(strstr(da->ios, "com.apple.xpc.launchd|2026-12-07 10:20:00 <Notice>: SpringBoard ready") != NULL);
    assert(da->ping_ok && da->phase_ok && da->touch_ok && da->snap_rsp_ok);
    assert(da->snap_eof == 1 && da->snap_len == da->snap_meta.encoded_bytes);

    static uint8_t raw_out[320 * 240 * 3];
    if (da->snap_meta.encoding == QUL_SNAP_ENC_LZ4) {
        size_t dlen = qul_lz4_decompress(da->snap_buf, da->snap_len, raw_out, sizeof(raw_out));
        assert(dlen == sizeof(bm->pixels));
    } else {
        memcpy(raw_out, da->snap_buf, sizeof(raw_out));
    }
    assert(qul_crc32c(0u, raw_out, sizeof(raw_out)) == da->snap_meta.raw_crc32c);
    assert(memcmp(raw_out, bm->pixels, sizeof(raw_out)) == 0);

    free(da);
    free(dec);
    free(bm);
    puts("PASS bridge_e2e");
}

int main(void)
{
    assert(qul_nt01_parse_mode("debug") == QUL_MODE_DEBUG);
    assert(qul_nt01_parse_mode("handoff") == QUL_MODE_HANDOFF);
    assert(qul_nt01_parse_mode("ios") == QUL_MODE_IOS);
    assert(qul_nt01_parse_mode("off") == QUL_MODE_OFF);
    assert(qul_nt01_parse_mode(NULL) == QUL_MODE_OFF);

    static uint8_t arena_mem[NT01_QUL_ARENA_SIZE];
    QulFwLog fw;
    assert(qul_fw_log_init(&fw, arena_mem, sizeof(arena_mem), UINT64_C(0x6ba59438),
                           0x10000u, 0x60000u, 0x40000u));
    qul_fw_log_line(&fw, 10u, "UEFI QulFwLog ready");

    assert(qul_nt01_early_attach(arena_mem, sizeof(arena_mem)) == 1);
    assert(qul_nt01_klog_write(0u, 100u, 1u, "early boot line", 15u) > 0u);
    assert(qul_nt01_klog_write(0u, 100u, 2u, "early boot line", 15u) == 0u);

    struct mock_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.dsts = 4u;
    struct qul_platform_ops ops = {
        .cookie = &hw,
        .read32 = mock_rd,
        .write32 = mock_wr
    };
    struct qul_handoff_callbacks cbs = {
        .cookie = &hw,
        .on_ios_attach = mock_ios_attach
    };

    assert(qul_nt01_start(QUL_MODE_HANDOFF, &ops, &cbs) == 1);
    assert(qul_nt01_request_handoff(1u) == 1);
    assert(hw.ios_attached == 1);

    test_bridge_e2e();
    puts("PASS test_nt01_bridge");
    return 0;
}
