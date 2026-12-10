/* SPDX-License-Identifier: MIT */
#include "QulNt01Kernel.h"
#include "nt01_sm8650.h"

#ifdef KERNEL
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern int armcpu_spi_attach(uint32_t intid, int edge, void (*cb)(void *), void *arg,
                             uint32_t *out_a, uint64_t *out_b);
#endif

static struct qul_dwc3_dma_arena g_nt01_dma __attribute__((aligned(4096)));
static QulArena g_nt01_arena;
static struct qul_xnu_log_ctx g_nt01_early_logs;
static struct qul_runtime g_nt01_rt;
static int g_nt01_arena_ready = 0;
static int g_nt01_rt_ready = 0;

static int str_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

enum qul_usb_mode qul_nt01_parse_mode(const char *arg_val)
{
    if (!arg_val || !arg_val[0])
        return QUL_MODE_OFF;
    if (str_eq(arg_val, "debug") || str_eq(arg_val, "1"))
        return QUL_MODE_DEBUG;
    if (str_eq(arg_val, "handoff") || str_eq(arg_val, "2"))
        return QUL_MODE_HANDOFF;
    if (str_eq(arg_val, "ios") || str_eq(arg_val, "3"))
        return QUL_MODE_IOS;
    return QUL_MODE_OFF;
}

#ifdef KERNEL
struct nt01_mmio_win {
    uint64_t pa;
    uint64_t size;
    vm_offset_t va;
};

static struct nt01_mmio_win g_wins[8];
static size_t g_win_count = 0u;

static void map_win(uint64_t pa, uint64_t size)
{
    if (!pa || !size || g_win_count >= 8u) return;
    g_wins[g_win_count].pa = pa;
    g_wins[g_win_count].size = size;
    g_wins[g_win_count].va = ml_io_map((vm_offset_t)pa, (vm_size_t)size);
    g_win_count++;
}

static volatile uint32_t *lookup_mmio(uint64_t pa)
{
    for (size_t i = 0u; i < g_win_count; ++i) {
        if (pa >= g_wins[i].pa && pa - g_wins[i].pa + 4u <= g_wins[i].size && g_wins[i].va) {
            return (volatile uint32_t *)(uintptr_t)(g_wins[i].va + (pa - g_wins[i].pa));
        }
    }
    return NULL;
}

static uint32_t kern_read32(void *cookie, uint64_t pa)
{
    (void)cookie;
    volatile uint32_t *p = lookup_mmio(pa);
    return p ? *p : 0u;
}

static void kern_write32(void *cookie, uint64_t pa, uint32_t val)
{
    (void)cookie;
    volatile uint32_t *p = lookup_mmio(pa);
    if (p) *p = val;
}

static void kern_delay_us(void *cookie, uint32_t us)
{
    (void)cookie;
    clock_delay_us(us);
}

static void kern_barrier(void *cookie)
{
    (void)cookie;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void nt01_dwc3_irq_trampoline(void *arg)
{
    (void)arg;
    if (g_nt01_rt_ready && g_nt01_rt.state == QUL_STATE_EARLY_ACTIVE)
        (void)qul_dwc3_irq(&g_nt01_rt.dwc3);
}
#endif /* KERNEL */

int qul_nt01_early_attach(void *arena_va_override, uint32_t arena_bytes)
{
    void *va = arena_va_override;
    uint32_t sz = arena_bytes ? arena_bytes : NT01_QUL_ARENA_SIZE;

#ifdef KERNEL
    if (!va) {
        va = (void *)(uintptr_t)ml_io_map_wcomb((vm_offset_t)NT01_QUL_ARENA_PA,
                                                 (vm_size_t)sz);
    }
#endif
    if (!va)
        return 0;

    if (!qul_arena_attach(&g_nt01_arena, va, sz)) {
        /* If UEFI did not pre-initialize, initialize fresh arena in XNU */
        if (!qul_arena_init(&g_nt01_arena, va, sz, 0u,
                            0x10000u, 0x60000u, 0x40000u)) {
            return 0;
        }
    }
    qul_xnu_hooks_init(&g_nt01_early_logs, &g_nt01_arena);
    g_nt01_arena_ready = 1;
    return 1;
}

int qul_nt01_start(enum qul_usb_mode mode,
                   const struct qul_platform_ops *ops_override,
                   const struct qul_handoff_callbacks *cbs_override)
{
    if (!g_nt01_arena_ready)
        return 0;

#ifdef KERNEL
    if (mode == QUL_MODE_OFF) {
        char arg_buf[32] = {0};
        if (PE_parse_boot_argn("usblink", arg_buf, sizeof(arg_buf)))
            mode = qul_nt01_parse_mode(arg_buf);
    }
#endif
    if (mode == QUL_MODE_OFF)
        return 0;

    const struct qul_platform_ops *ops = ops_override;

#ifdef KERNEL
    struct qul_platform_ops ops_local = {0};
    if (!ops) {
        map_win(qul_board_nt01_sm8650.dwc3_base, 0x100000u);
        map_win(qul_board_nt01_sm8650.gcc_base, 0x200000u);
        map_win(qul_board_nt01_sm8650.tcsr_base & ~UINT64_C(0xfff), 0x1000u);
        map_win(qul_board_nt01_sm8650.hs_phy_base, 0x1000u);
        map_win(qul_board_nt01_sm8650.ss_phy_base, 0x3000u);
        map_win(qul_board_nt01_sm8650.smmu_base, 0xd0000u);

        ops_local.read32 = kern_read32;
        ops_local.write32 = kern_write32;
        ops_local.delay_us = kern_delay_us;
        ops_local.barrier = kern_barrier;
        ops = &ops_local;
    }
#endif
    if (!ops)
        return 0;

    struct qul_dwc3_identity id = {
        .vid = 0x1209u,
        .pid = 0x316eu,
        .manufacturer = "QcomUsbLink",
        .product = "NT01 HighSpeed Mux",
        .serial = "VELOXNUQUL1"
    };

    uint64_t dma_iova = (uint64_t)(uintptr_t)&g_nt01_dma;
    if (!qul_runtime_init(&g_nt01_rt, mode, &qul_board_nt01_sm8650, ops,
                          &g_nt01_dma, dma_iova, &g_nt01_arena, &id, cbs_override)) {
        return 0;
    }

#ifdef KERNEL
    (void)armcpu_spi_attach(qul_board_nt01_sm8650.gic_intid, 0,
                            nt01_dwc3_irq_trampoline, NULL, NULL, NULL);
#endif
    g_nt01_rt_ready = 1;
    return 1;
}

size_t qul_nt01_klog_write(uint32_t cpu_id, uint64_t ts_us,
                           uint8_t source_id, const char *msg, size_t len)
{
    if (!g_nt01_arena_ready) return 0u;
    struct qul_xnu_log_ctx *ctx = g_nt01_rt_ready ? &g_nt01_rt.logs : &g_nt01_early_logs;
    return qul_kern_log_write(ctx, cpu_id, ts_us, source_id, msg, len);
}

size_t qul_nt01_oslog_tap(int pid, const char *proc_name, uint8_t level,
                          uint64_t ts_us, const char *msg, size_t len)
{
    if (!g_nt01_arena_ready) return 0u;
    struct qul_xnu_log_ctx *ctx = g_nt01_rt_ready ? &g_nt01_rt.logs : &g_nt01_early_logs;
    return qul_ios_oslog_tap(ctx, pid, proc_name, level, ts_us, msg, len);
}

void qul_nt01_tick(void)
{
    if (g_nt01_rt_ready)
        (void)qul_runtime_tick(&g_nt01_rt);
}

void qul_nt01_panic_flush(void)
{
    if (g_nt01_rt_ready)
        qul_runtime_panic_flush(&g_nt01_rt);
}

int qul_nt01_request_handoff(uint32_t reason)
{
    if (!g_nt01_rt_ready) return 0;
    return qul_runtime_handoff_to_ios(&g_nt01_rt, reason);
}

struct qul_runtime *qul_nt01_runtime(void)
{
    return g_nt01_rt_ready ? &g_nt01_rt : NULL;
}

QulArena *qul_nt01_arena(void)
{
    return g_nt01_arena_ready ? &g_nt01_arena : NULL;
}
