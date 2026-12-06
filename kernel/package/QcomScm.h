/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Secure channel manager calls of the peripheral authentication service (PAS) in the SMCCC convention: the function id (standard call,
 * SMC64, SiP owner, service 2) and the argument-type word in x1. The SMC itself lives in the kernel glue; these encoders are what the
 * host tests check. */
#ifndef QCOM_SCM_H
#define QCOM_SCM_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_SCM_SVC_PIL 0x02u
#define QCOM_SCM_PAS_INIT_IMAGE 0x01u
#define QCOM_SCM_PAS_MEM_SETUP 0x02u
#define QCOM_SCM_PAS_AUTH_AND_RESET 0x05u
#define QCOM_SCM_PAS_SHUTDOWN 0x06u
#define QCOM_SCM_PAS_IS_SUPPORTED 0x07u
#define QCOM_SCM_VAL 0u
#define QCOM_SCM_RO 1u
#define QCOM_SCM_RW 2u
#define QCOM_SCM_INTERRUPTED 1    /* x0 of a call the secure world wants resumed (x6 carries its session) */
#define QCOM_SCM_WAITQ_SLEEP 2    /* x0 when TZ sleeps call on wait-queue (x1=wq_ctx, x2=smc_call_ctx) */
#define QCOM_SCM_SVC_WAITQ 0x24u
#define QCOM_SCM_WAITQ_RESUME 0x02u
#define QCOM_SCM_WAITQ_GET_WQ_CTX 0x03u
#define QCOM_SCM_WAITQ_ACK_COMPLETE 0x04u
#define QCOM_SCM_V2_EBUSY (-12)   /* busy: retry after a pause */
#define QCOM_SCM_V2_EBUSY_ALT (-16)

static inline uint32_t qcom_scm_fn(uint32_t svc, uint32_t cmd)
{
    return (1u << 30) /* SMC64 */ | (2u << 24) /* SiP */ | ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

static inline uint32_t qcom_scm_fast_fn(uint32_t svc, uint32_t cmd)
{
    return (1u << 31) /* FAST */ | (1u << 30) /* SMC64 */ | (2u << 24) /* SiP */ |
           ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

/* Argument count in bits 3:0, the type of argument i in bits 5+2i:4+2i. */
static inline uint32_t qcom_scm_args(unsigned count, unsigned t0, unsigned t1, unsigned t2)
{
    return (count & 0xfu) | (t0 & 3u) << 4 | (t1 & 3u) << 6 | (t2 & 3u) << 8;
}

typedef struct QcomScmCallResult {
    int64_t  x0;
    uint64_t x1;
    uint64_t x2;
    uint64_t x3;
    uint64_t x6;
    uint32_t resumes;
    uint32_t waitq_sleeps;
    uint32_t waitq_polls;
    uint32_t busy_retries;
    int32_t  cpu_start;
    int32_t  cpu_end;
    uint32_t elapsed_ms;
} QcomScmCallResult;

typedef struct QcomScmRegs {
    uint64_t x0, x1, x2, x3, x4, x5, x6, x7;
} QcomScmRegs;

typedef void (*qcom_scm_smc_fn_t)(void *ctx, QcomScmRegs *regs);
typedef void (*qcom_scm_sleep_ms_fn_t)(void *ctx, uint32_t ms);

static inline void qcom_scm_execute_smc(
    uint64_t fn, uint64_t arginfo,
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint32_t max_busy, uint32_t busy_sleep_ms,
    qcom_scm_smc_fn_t smc_cb, qcom_scm_sleep_ms_fn_t sleep_ms_cb, void *ctx,
    QcomScmCallResult *res)
{
    if (!res) return;
    res->x0 = -1;
    res->x1 = res->x2 = res->x3 = res->x6 = 0;
    res->resumes = 0;
    res->waitq_sleeps = 0;
    res->waitq_polls = 0;
    res->busy_retries = 0;
    res->cpu_start = -1;
    res->cpu_end = -1;
    res->elapsed_ms = 0;
    if (!smc_cb) {
        res->x0 = -22;
        return;
    }

    const uint32_t busy_limit = max_busy ? max_busy : 1u;
    for (uint32_t busy = 0; busy < busy_limit; ++busy) {
        uint64_t cur_fn = fn, cur_arginfo = arginfo;
        uint64_t cur_a0 = a0, cur_a1 = a1, cur_a2 = a2, cur_a3 = a3, session = 0;
        for (;;) {
            QcomScmRegs r = { cur_fn, cur_arginfo, cur_a0, cur_a1, cur_a2, cur_a3, session, 0 };
            smc_cb(ctx, &r);
            const int64_t s0 = (int64_t)r.x0;
            res->x0 = s0;
            res->x1 = r.x1;
            res->x2 = r.x2;
            res->x3 = r.x3;
            res->x6 = r.x6;
            if (s0 == QCOM_SCM_INTERRUPTED && res->resumes < 100000u) {
                ++res->resumes;
                cur_fn = QCOM_SCM_INTERRUPTED;
                session = r.x6;
                continue;
            }
            if (s0 == QCOM_SCM_WAITQ_SLEEP && res->waitq_sleeps < 500u) {
                ++res->waitq_sleeps;
                const uint64_t wq_ctx = r.x1;
                const uint64_t smc_call_ctx = r.x2;
                for (uint32_t poll = 0; poll < 40u; ++poll) {
                    ++res->waitq_polls;
                    QcomScmRegs wq = {
                        qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_GET_WQ_CTX),
                        qcom_scm_args(0, 0, 0, 0),
                        0, 0, 0, 0, 0, 0
                    };
                    smc_cb(ctx, &wq);
                    const int64_t wq_rc = (int64_t)wq.x0;
                    if (wq_rc == 0) {
                        const uint64_t woken = wq.x1;
                        const uint64_t more = wq.x3;
                        if (woken != 0) {
                            QcomScmRegs ack = {
                                qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_ACK_COMPLETE),
                                qcom_scm_args(1, 0, 0, 0),
                                woken, 0, 0, 0, 0, 0
                            };
                            smc_cb(ctx, &ack);
                            if (woken == wq_ctx) break;
                            if (more != 0) continue;
                        }
                        if (sleep_ms_cb) sleep_ms_cb(ctx, 5u);
                        continue;
                    }
                    if (wq_rc == QCOM_SCM_V2_EBUSY || wq_rc == QCOM_SCM_V2_EBUSY_ALT) {
                        if (sleep_ms_cb) sleep_ms_cb(ctx, 5u);
                        continue;
                    }
                    /* Unsupported or unrecognized error from GET_WQ_CTX: wait briefly once, then fall through to resume. */
                    if (sleep_ms_cb) sleep_ms_cb(ctx, 5u);
                    break;
                }
                cur_fn = qcom_scm_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_RESUME);
                cur_arginfo = qcom_scm_args(1, 0, 0, 0);
                cur_a0 = smc_call_ctx;
                cur_a1 = 0;
                cur_a2 = 0;
                cur_a3 = 0;
                session = 0;
                continue;
            }
            break;
        }
        if ((res->x0 == QCOM_SCM_V2_EBUSY || res->x0 == QCOM_SCM_V2_EBUSY_ALT) && (busy + 1u < busy_limit)) {
            ++res->busy_retries;
            if (sleep_ms_cb && busy_sleep_ms) sleep_ms_cb(ctx, busy_sleep_ms);
            continue;
        }
        break;
    }
}

void nt01_scm_call(uint64_t fn, uint64_t arginfo,
                   uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint32_t max_busy, uint32_t busy_sleep_ms,
                   QcomScmCallResult *out);

/* IPCC (the inter-processor doorbells): a doorbell id is client << 16 | signal. */
#define QCOM_IPCC_SEND 0x0cu
#define QCOM_IPCC_RECV_ID 0x10u
#define QCOM_IPCC_RECV_ENABLE 0x14u
#define QCOM_IPCC_RECV_DISABLE 0x18u
#define QCOM_IPCC_RECV_CLEAR 0x1cu
#define QCOM_IPCC_NONE 0xffffffffu
#define QCOM_IPCC_CLIENT_AOP 0u
#define QCOM_IPCC_CLIENT_LPASS 3u
#define QCOM_IPCC_SIGNAL_GLINK_QMP 0u
#define QCOM_IPCC_SIGNAL_SMP2P 2u
static inline uint32_t qcom_ipcc_id(uint32_t client, uint32_t signal) {return client << 16 | (signal & 0xffff);}

#ifdef __cplusplus
}
#endif

#endif
