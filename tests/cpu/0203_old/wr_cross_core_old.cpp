/* SPDX-License: Apache-2.0 */
//
// wr_cross_core_old — 0203_old 第一版存档件（C 族 4/5：跨核接棒）。
// 第一版 = 创建提交 80aa6bd2 原样，唯一例外 = 2026-12-08 用户裁决的
// seqlock 竞态修法（与 0203_pattern/wr_cross_core.cpp 同款同步应用）：
// 第一版的"等一个读者 ack"部分隔离挡不住慢读者写读重叠（0102 全核 8s
// 1933 行假 torn、0203 机 117/126 核 3.81s 同源实证），按裁决保留修法
// 免假阳。其余保持第一版形态：无 fracture 钮（auto-40 微段原样）、原
// 检测面（5×str/双×ldr asm 原样）。
// 公告栏链的跨核本意：写读经一致性路径接力（release/acquire 序）。
// 写者 CAS 认领（双写者保护）+ 读者轮询读回（0203_pattern C4）。
// 2026-12-08 协议修正（seqlock 化，可靠性与有效性同修）：写者先翻奇
// epoch 再写 5 槽、写毕翻偶发布；读者只观察偶数（稳定发布态），双读不同
// 时复核 epoch——变了=写者合法推进（写读重叠）作废重试，没变=真撕裂才
// fail。修法只关误报窗、不动被测硬件路径。

#include "wr_shared.h"

namespace {
struct CrossState {
    alignas(64) std::atomic<uint32_t> wlock;   // 写者互斥（双写者保护）
    alignas(64) std::atomic<uint64_t> epoch;   // 发布序（seqlock：奇=写进行中，偶=稳定发布）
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
            // seqlock 写侧第一步：先翻奇（写进行中）。奇号必须先于本轮 5 槽
            // store 对所有观察者可见——依 kernel write_seqcount_begin 范式，
            // 在递增与 store 之间放显式全栅栏（dmb ish）：仅靠 acq_rel RMW
            // 的 acquire 半序在本机实证不足（2026-12-09 全核复跑 248 例
            // "epoch stable"假 torn；objdump 已证指令序正确，判为 LSE 原子
            // 与普通 store 的可见性路径不同路，机理待深究，栅栏关死）。
            st->epoch.fetch_add(1, std::memory_order_acq_rel);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            for (int s = 0; s < 5; ++s)
                __asm__ volatile("str %0, [%1]" : : "r" (vals[s]),
                                 "r" (st->shared + s) : "memory");
            // release 发布（翻偶——读者只见偶数稳定态）。
            std::atomic_thread_fence(std::memory_order_release);
            uint64_t ep_published = st->epoch.fetch_add(
                1, std::memory_order_release) + 1;
            // 轮次节流（pacing，非正确性依赖）：等至少一个读者确认读毕
            // 再写下一轮。2026-12-07 的"等一个读者 ack"部分隔离曾留下慢
            // 读者写读重叠窗（cpu 145/167/181 三段 torn 实录）——正确性
            // 现已由 seqlock 读者复核关死，此等待仅保留节流。单 worker 无
            // 读者——跳过等待（原版死等到超时 → no rounds 实录，-n 1 门
            // 槛坑家族再添一员）。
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
        // 读者：轮询 epoch 稳定发布态（偶数）后读回核对（acquire）。
        uint64_t last = 0;
        do {
            uint64_t ep = st->epoch.load(std::memory_order_acquire);
            if (ep != last && ep > 0 && (ep & 1) == 0) {
                last = ep;
                // 偶数 ep 发布的是第 ep/2 轮的值（奇=写进行中，跳过重试）。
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
                        // seqlock 复核（修法核心）。先立 load-load 栅栏
                        // （dmb ishld，kernel read_seqcount_retry 的 smp_rmb
                        // 同款）：弱序 ARM 上复核 ldar 可被推测提前到两次
                        // 数据 ldr 之前执行、从尚未失效的旧 epoch 行取值，
                        // 造成"epoch stable"假象——2026-12-09 全核复跑 248
                        // 例实证（写侧栅栏已加仍不净，根因在此）。
                        std::atomic_thread_fence(
                            std::memory_order_acquire);
                        // epoch 变了（写者已翻奇/翻偶推进）= 合法写读重叠，
                        // 本次观察作废重试；epoch 未变而两次读不同 = 真撕
                        // 裂，fail。
                        uint64_t ep_now = st->epoch.load(
                            std::memory_order_acquire);
                        if (ep_now != ep)
                            break;
                        ++bad;
                        report_fail_msg(
                            "wr_cross_core_old: slot %d epoch %llu stable "
                            "across recheck, read %016llx then %016llx — "
                            "cross-core reload torn between consecutive "
                            "acquire reads (cpu %d)",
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
        report_fail_msg("wr_cross_core_old: %llu bad rounds survived to "
                        "cleanup (rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("wr_cross_core_old: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(wr_cross_core_old,
             "Cross-core write-then-reload relay (C4 of the 0203 panic "
             "five-form stress family — the 公告栏's true cross-core "
             "intent): the CAS-claimed writer five-stores then "
             "release-publishes an epoch; readers on other cores "
             "acquire-poll the even (stable-published) epochs and "
             "reload-check with consecutive-double-read tear detection; "
             "a flip between two acquire reads is reported torn only "
             "when the epoch stays stable across a seqlock recheck — "
             "first-version archive with the same race fix applied "
             "(auto-40 microsegmentation form preserved) (ARM64)")
    .test_init = c4_init,
    .test_run = c4_run,
    .test_cleanup = c4_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
