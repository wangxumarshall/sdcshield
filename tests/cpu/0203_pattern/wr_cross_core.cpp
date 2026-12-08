/* SPDX-License-Identifier: Apache-2.0 */
//
// wr_cross_core — C 族 4/5：跨核接棒（A 核五连写→B 核读回核对）。
// 公告栏链的跨核本意：写读经一致性路径接力（release/acquire 序）。
// 写者 CAS 认领（双写者保护）+ 读者轮询读回（0203_pattern C4）。

#include "wr_shared.h"

namespace {
struct CrossState {
    alignas(64) std::atomic<uint32_t> wlock;   // 写者互斥（双写者保护）
    alignas(64) std::atomic<uint64_t> epoch;   // 发布序（release/acquire）
    alignas(64) uint64_t shared[5];            // 接力公告栏（共享 5 槽）
    alignas(64) std::atomic<uint64_t> ack;     // 读者确认计数
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};
}

static int c4_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new CrossState();
    st->wlock.store(0, std::memory_order_relaxed);
    st->epoch.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 5; ++i)
        st->shared[i] = 0;
    st->ack.store(0, std::memory_order_relaxed);
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int c4_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<CrossState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rnd = random64();
    uint64_t rounds = 0, bad = 0;

    // 写者：CAS 认领（首 worker）。
    uint32_t expected = 0;
    bool is_writer = st->wlock.compare_exchange_strong(
        expected, 1, std::memory_order_acq_rel);
    if (is_writer) {
        do {
            uint64_t ep = st->epoch.load(std::memory_order_relaxed);
            // 五连写（值 = val(rnd, ep, slot)）。
            uint64_t vals[5];
            for (int s = 0; s < 5; ++s)
                vals[s] = wr::val(rnd, ep, s);
            for (int s = 0; s < 5; ++s)
                __asm__ volatile("str %0, [%1]" : : "r" (vals[s]),
                                 "r" (st->shared + s) : "memory");
            // release 发布。
            std::atomic_thread_fence(std::memory_order_release);
            uint64_t ep_published = st->epoch.fetch_add(
                1, std::memory_order_release) + 1;
            // 轮次隔离：等至少一个读者确认读毕再写下一轮（否则读者
            // 双读窗内本写者并发写下一轮——竞态误报实录 2026-12-07：
            // cpu 145/167/181 三段"torn"实为写读重叠，非撕裂）。
            // 单 worker 无读者——跳过等待（原版死等到超时 → no rounds
            // 实录，-n 1 门槛坑家族再添一员）。
            while (thread_count() > 1
                   && st->ack.load(std::memory_order_acquire) < ep_published
                   && test_time_condition(test))
                __asm__ volatile("yield");
            ++rounds;   // 记账提前（写+发布已发生——尾段超时跳过
                        // 记账是 -n 1 'no rounds' 根因，2026-12-07 实录）
            if (!test_time_condition(test))
                break;
        } while (test_time_condition(test));
        st->wlock.store(0, std::memory_order_release);
    } else {
        // 读者：轮询 epoch 变化后读回核对（acquire）。
        uint64_t last = 0;
        do {
            uint64_t ep = st->epoch.load(std::memory_order_acquire);
            if (ep != last && ep > 0) {
                last = ep;
                // ep 发布的是第 ep-1 轮的值。
                for (int s = 0; s < 5; ++s) {
                    uint64_t got;
                    __asm__ volatile("ldr %0, [%1]" : "=r" (got)
                                     : "r" (st->shared + s) : "memory");
                    // 读者不知写者 rnd——稳定校验：连续读两次相同
                    //（跨核撕裂即两次不同）。
                    uint64_t got2;
                    __asm__ volatile("ldr %0, [%1]" : "=r" (got2)
                                     : "r" (st->shared + s) : "memory");
                    if (got != got2) {
                        ++bad;
                        report_fail_msg(
                            "wr_cross_core: slot %d epoch %llu read "
                            "%016llx then %016llx — cross-core reload "
                            "torn between consecutive acquire reads "
                            "(cpu %d)",
                            s, (unsigned long long)ep,
                            (unsigned long long)got,
                            (unsigned long long)got2, self_cpu);
                        break;
                    }
                }
                if (bad)
                    break;
                // 确认本 published 轮（写者以 ack>=published 为继续条件）。
                if (st->ack.load(std::memory_order_relaxed) < ep)
                    st->ack.fetch_add(1, std::memory_order_release);
            }
            ++rounds;
        } while (test_time_condition(test));
    }

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int c4_finish(struct test *test)
{
    auto *st = static_cast<CrossState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("wr_cross_core: %llu bad rounds survived to "
                        "cleanup (rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("wr_cross_core: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(wr_cross_core,
             "Cross-core write-then-reload relay (C4 of the 0203 panic "
             "five-form stress family — the 公告栏's true cross-core "
             "intent): the CAS-claimed writer five-stores then "
             "release-publishes an epoch; readers on other cores "
             "acquire-poll and reload-check with consecutive-double-read "
             "tear detection (any flip between two acquire reads = torn "
             "visibility) (ARM64)")
    .test_init = c4_init,
    .test_run = c4_run,
    .test_cleanup = c4_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
