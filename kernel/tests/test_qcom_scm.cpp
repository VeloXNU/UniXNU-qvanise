// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test (ASan/UBSan) for Qualcomm SCM state machine, WAITQ protocol,
// EBUSY retries, and ticket lock mutual exclusion.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "QcomScm.h"

namespace {

struct MockStep {
    uint64_t expected_fn;
    bool     check_a0;
    uint64_t expected_a0;
    bool     check_a6;
    uint64_t expected_a6;
    int64_t  ret_x0;
    uint64_t ret_x1;
    uint64_t ret_x2;
    uint64_t ret_x3;
    uint64_t ret_x6;
};

struct MockState {
    std::vector<MockStep> steps;
    size_t                index = 0;
    uint32_t              sleep_calls = 0;
    uint64_t              sleep_ms_total = 0;
};

static void mock_smc(void *ctx, QcomScmRegs *regs)
{
    auto *st = static_cast<MockState *>(ctx);
    assert(st->index < st->steps.size());
    const MockStep &step = st->steps[st->index++];
    assert(regs->x0 == step.expected_fn);
    if (step.check_a0) assert(regs->x2 == step.expected_a0);
    if (step.check_a6) assert(regs->x6 == step.expected_a6);
    regs->x0 = static_cast<uint64_t>(step.ret_x0);
    regs->x1 = step.ret_x1;
    regs->x2 = step.ret_x2;
    regs->x3 = step.ret_x3;
    regs->x6 = step.ret_x6;
}

static void mock_sleep_ms(void *ctx, uint32_t ms)
{
    auto *st = static_cast<MockState *>(ctx);
    ++st->sleep_calls;
    st->sleep_ms_total += ms;
}

static void test_immediate_success()
{
    const uint64_t fn = qcom_scm_fn(0x06u, 0x01u);
    MockState st;
    st.steps.push_back({fn, true, 0x22801u, true, 0, 0, 1, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 0x22801u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == st.steps.size());
    assert(res.x0 == 0 && res.x1 == 1);
    assert(res.resumes == 0 && res.waitq_sleeps == 0 && res.busy_retries == 0);
    assert(st.sleep_calls == 0);
}

static void test_interrupted_x5_preserves_session()
{
    const uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET);
    MockState st;
    st.steps.push_back({fn, true, 1u, true, 0, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x101});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x101, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x202});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x202, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x303});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x303, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x404});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x404, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x505});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x505, 0, 0, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 1u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == st.steps.size());
    assert(res.x0 == 0 && res.x1 == 0);
    assert(res.resumes == 5 && res.waitq_sleeps == 0 && res.busy_retries == 0);
}

static void test_waitq_sleep_get_ctx_and_ack()
{
    const uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET);
    const uint64_t get_fn = qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_GET_WQ_CTX);
    const uint64_t ack_fn = qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_ACK_COMPLETE);
    const uint64_t res_fn = qcom_scm_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_RESUME);

    MockState st;
    // Initial SMC sleeps on wq_ctx=0x44, smc_call_ctx=0xfeed0001
    st.steps.push_back({fn, true, 36u, true, 0, QCOM_SCM_WAITQ_SLEEP, 0x44, 0xfeed0001ULL, 0, 0});
    // Poll 1: unrelated woken context 0x11, more_pending=0 -> ack 0x11 then sleep 5ms
    st.steps.push_back({get_fn, false, 0, false, 0, 0, 0x11, 0, 0, 0});
    st.steps.push_back({ack_fn, true, 0x11, false, 0, 0, 0, 0, 0, 0});
    // Poll 2: matching wq_ctx 0x44 -> ack 0x44 then break immediately to WAITQ_RESUME
    st.steps.push_back({get_fn, false, 0, false, 0, 0, 0x44, 0, 0, 0});
    st.steps.push_back({ack_fn, true, 0x44, false, 0, 0, 0, 0, 0, 0});
    // Resume returns success
    st.steps.push_back({res_fn, true, 0xfeed0001ULL, true, 0, 0, 0, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 36u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == st.steps.size());
    assert(res.x0 == 0 && res.x1 == 0);
    assert(res.waitq_sleeps == 1 && res.waitq_polls == 2);
    assert(st.sleep_calls == 1 && st.sleep_ms_total == 5);
}

static void test_waitq_nested_interrupted_and_second_sleep()
{
    const uint64_t fn = qcom_scm_fn(0x28u, 1u);
    const uint64_t get_fn = qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_GET_WQ_CTX);
    const uint64_t ack_fn = qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_ACK_COMPLETE);
    const uint64_t res_fn = qcom_scm_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_RESUME);

    MockState st;
    st.steps.push_back({fn, true, 11u, true, 0, QCOM_SCM_WAITQ_SLEEP, 0x7, 0xaaa1, 0, 0});
    st.steps.push_back({get_fn, false, 0, false, 0, 0, 0x7, 0, 0, 0});
    st.steps.push_back({ack_fn, true, 0x7, false, 0, 0, 0, 0, 0, 0});
    // Resume gets INTERRUPTED twice, then sleeps a second time!
    st.steps.push_back({res_fn, true, 0xaaa1, true, 0, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x77});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x77, QCOM_SCM_INTERRUPTED, 0, 0, 0, 0x88});
    st.steps.push_back({QCOM_SCM_INTERRUPTED, false, 0, true, 0x88, QCOM_SCM_WAITQ_SLEEP, 0x9, 0xbbb2, 0, 0});
    // Second waitq drains an unrelated context with more_pending=1 (no extra sleep!), then 0x9
    st.steps.push_back({get_fn, false, 0, false, 0, 0, 0x1, 0, 1, 0});
    st.steps.push_back({ack_fn, true, 0x1, false, 0, 0, 0, 0, 0, 0});
    st.steps.push_back({get_fn, false, 0, false, 0, 0, 0x9, 0, 0, 0});
    st.steps.push_back({ack_fn, true, 0x9, false, 0, 0, 0, 0, 0, 0});
    st.steps.push_back({res_fn, true, 0xbbb2, true, 0, 0, 0, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 11u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == st.steps.size());
    assert(res.x0 == 0);
    assert(res.waitq_sleeps == 2 && res.waitq_polls == 3 && res.resumes == 2);
    assert(st.sleep_calls == 0);
}

static void test_waitq_unsupported_get_ctx_fallback()
{
    const uint64_t fn = qcom_scm_fn(0x28u, 1u);
    const uint64_t get_fn = qcom_scm_fast_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_GET_WQ_CTX);
    const uint64_t res_fn = qcom_scm_fn(QCOM_SCM_SVC_WAITQ, QCOM_SCM_WAITQ_RESUME);

    MockState st;
    st.steps.push_back({fn, true, 11u, true, 0, QCOM_SCM_WAITQ_SLEEP, 0x5, 0xccc3, 0, 0});
    st.steps.push_back({get_fn, false, 0, false, 0, -1, 0, 0, 0, 0}); // unsupported
    st.steps.push_back({res_fn, true, 0xccc3, true, 0, 0, 0, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 11u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == st.steps.size());
    assert(res.x0 == 0);
    assert(res.waitq_sleeps == 1 && res.waitq_polls == 1);
    assert(st.sleep_calls == 1 && st.sleep_ms_total == 5);
}

static void test_ebusy_recovery_and_exhaustion()
{
    const uint64_t fn = qcom_scm_fn(0x02u, 0x05u);
    {
        MockState st;
        st.steps.push_back({fn, true, 36u, true, 0, QCOM_SCM_V2_EBUSY, 0, 0, 0, 0});
        st.steps.push_back({fn, true, 36u, true, 0, QCOM_SCM_V2_EBUSY_ALT, 0, 0, 0, 0});
        st.steps.push_back({fn, true, 36u, true, 0, 0, 0, 0, 0, 0});

        QcomScmCallResult res = {};
        qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 36u, 0, 0, 0,
                             5u, 15u, mock_smc, mock_sleep_ms, &st, &res);
        assert(st.index == st.steps.size());
        assert(res.x0 == 0 && res.busy_retries == 2);
        assert(st.sleep_calls == 2 && st.sleep_ms_total == 30);
    }
    {
        MockState st;
        for (int i = 0; i < 4; ++i)
            st.steps.push_back({fn, true, 36u, true, 0, QCOM_SCM_V2_EBUSY, 0, 0, 0, 0});

        QcomScmCallResult res = {};
        qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 36u, 0, 0, 0,
                             4u, 10u, mock_smc, mock_sleep_ms, &st, &res);
        assert(st.index == st.steps.size());
        assert(res.x0 == QCOM_SCM_V2_EBUSY && res.busy_retries == 3);
        assert(st.sleep_calls == 3 && st.sleep_ms_total == 30);
    }
}

static void test_non_retryable_error()
{
    const uint64_t fn = qcom_scm_fn(0x28u, 1u);
    MockState st;
    st.steps.push_back({fn, true, 11u, true, 0, -1, 0x1234, 0, 0, 0});

    QcomScmCallResult res = {};
    qcom_scm_execute_smc(fn, qcom_scm_args(1, 0, 0, 0), 11u, 0, 0, 0,
                         20u, 30u, mock_smc, mock_sleep_ms, &st, &res);
    assert(st.index == 1);
    assert(res.x0 == -1 && res.x1 == 0x1234);
    assert(res.busy_retries == 0 && res.resumes == 0);
}

static void test_ticket_lock_mutual_exclusion()
{
    std::atomic<uint32_t> next{0}, owner{0};
    std::atomic<int> in_cs{0};
    uint64_t shared_counter = 0;
    constexpr int kThreads = 8;
    constexpr int kIters = 2000;

    auto lock = [&]() {
        const uint32_t my = next.fetch_add(1u, std::memory_order_acquire);
        while (owner.load(std::memory_order_acquire) != my)
            std::this_thread::yield();
    };
    auto unlock = [&]() {
        owner.fetch_add(1u, std::memory_order_release);
    };

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < kIters; ++i) {
                lock();
                const int active = in_cs.fetch_add(1, std::memory_order_acq_rel) + 1;
                assert(active == 1);
                ++shared_counter;
                in_cs.fetch_sub(1, std::memory_order_acq_rel);
                unlock();
            }
        });
    }
    for (auto &w : workers) w.join();
    assert(shared_counter == uint64_t(kThreads) * kIters);
    assert(next.load() == owner.load());
}

}  // namespace

int main()
{
    test_immediate_success();
    test_interrupted_x5_preserves_session();
    test_waitq_sleep_get_ctx_and_ack();
    test_waitq_nested_interrupted_and_second_sleep();
    test_waitq_unsupported_get_ctx_fallback();
    test_ebusy_recovery_and_exhaustion();
    test_non_retryable_error();
    test_ticket_lock_mutual_exclusion();
    std::puts("PASS: test_qcom_scm (8 suites, ASan/UBSan clean)");
    return 0;
}
