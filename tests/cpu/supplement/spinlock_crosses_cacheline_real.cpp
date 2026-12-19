/* SPDX-License-Identifier: Apache-2.0 */
//
// spinlock_crosses_cacheline_real — spinlock_crosses_cacheline 的同负载
// 真覆盖版（supplement_real U6，旧件 tests/cpu/spinlock/
// spinlock_crosses_cacheline.cpp）。
//
// 保留的负载（与旧件逐项相同）：自旋锁 + 锁内共享 counter RMW +
// per-thread local_sums 账本，join 后对账 Σlocal == counter；锁自旋
// CAS acquire/release + yield 提示（旧件同款）。
// 修正的覆盖：旧件声称"跨缓存行的锁"但其偏移搜索只锁起点且 8B 对齐
// 分配使锁永在行内（审计实锤三重假）——本版锁字 = **1B 原子**
// （atomic_ref<uint8_t>）置于 64B 对齐两行缓冲的 A 行尾梯度
// {48,56,60,62,63}（行界邻接的 1B——ARM64 上唯一可邻接行界的合法原子
// 宽度；8B 对齐原子跨界数学不可能，头注披露），锁保护的 counter 放
// **B 行**（跨行锁/数据对——原"crosses cacheline"语义在锁与被保护
// 数据关系上为真）；梯度逐档轮转（跨/不跨 8B 子边界两态都测）。
//
// 与批次 4 atomic_line_boundary_1b 的分工：后者是 6 槽梯度+双臂的
// 结构化真覆盖，本版是旧件锁+计数负载的同形态修正版。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int CC_OFFS[5] = {48, 56, 60, 62, 63};

struct Cc2State {
    alignas(64) uint8_t buf[128];       // A 行 [0,64) 锁梯度；B 行 [64,128) counter
    int         ncpu = 0;
    uint64_t   *local_sums = nullptr;
};

} // namespace

static inline void cc2_spin_lock(uint8_t &b)
{
    std::atomic_ref<uint8_t> lock(b);
    uint8_t expected = 0;
    while (!lock.compare_exchange_weak(expected, 1,
                                        std::memory_order_acquire)) {
        expected = 0;
#if defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__)
        __asm__ volatile("pause");
#else
        /* no arch-specific pause hint */
#endif
    }
}

static int cc2_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new Cc2State();
    memset(st->buf, 0, sizeof(st->buf));
    st->ncpu = ncpu;
    st->local_sums = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int cc2_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<Cc2State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t local = 0;
    do {
        // 梯度逐档轮转（跨/不跨 8B 子边界两态都测——每 N 轮换档）。
        int off = CC_OFFS[(int)((local >> 10) % 5)];
        // 旧件负载结构保留：锁 + 锁内 counter + 本地账本。
        cc2_spin_lock(st->buf[off]);
        uint32_t c;
        memcpy(&c, st->buf + 64, sizeof(c));     // B 行 counter（锁行跨行）
        c += 1;
        memcpy(st->buf + 64, &c, sizeof(c));
        std::atomic_ref<uint8_t>(st->buf[off]).store(0,
                                                      std::memory_order_release);
        ++local;
    } while (test_time_condition(test));

    st->local_sums[self_cpu] += local;
    return EXIT_SUCCESS;
}

static int cc2_finish(struct test *test)
{
    auto *st = static_cast<Cc2State *>(test->data);

    uint64_t sum_local = 0;
    for (int c = 0; c < st->ncpu; ++c)
        sum_local += st->local_sums[c];
    uint32_t counter;
    memcpy(&counter, st->buf + 64, sizeof(counter));
    int ret = EXIT_SUCCESS;
    if (counter != sum_local) {
        report_fail_msg("cross-line 1B-lock ledger broken: counter=%u "
                        "local sum=%llu — lost update on the line-boundary-"
                        "adjacent 1B lock protecting a cross-line counter",
                        (unsigned)counter, (unsigned long long)sum_local);
        ret = EXIT_FAILURE;
    } else if (sum_local == 0) {
        report_fail_msg("spinlock_crosses_cacheline_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->local_sums;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(spinlock_crosses_cacheline_real,
             "Line-boundary-adjacent 1B lock with a cross-line counter, "
             "REAL-LOAD port of the nominal spinlock_crosses_cacheline "
             "(whose offset search only checks the lock START and whose "
             "16B-aligned allocation kept the 8B lock strictly in-line — "
             "an aligned 2/4/8B atomic can never cross a line on ARM64, "
             "disclosed): the original lock + in-lock counter + ledger "
             "load is kept; the fix makes the lock a 1B atomic at A-line "
             "tail offsets {48,56,60,62,63} (the only legal boundary-"
             "adjacent width) guarding a counter on the B line (ARM64)")
    .test_init = cc2_init,
    .test_run = cc2_run,
    .test_cleanup = cc2_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
