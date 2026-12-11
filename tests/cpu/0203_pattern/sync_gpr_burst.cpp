/* SPDX-License-Identifier: Apache-2.0 */
//
// sync_gpr_burst — 全核同步 GPR 爆发（0203 双命中深分析判别臂，
// 纯 C++ 谱系 3/4）。
//
// 画像依据：开火条件两机理假说之一——全核负载下电压裕量（droop）。
// gdroop 谱系（fmov_train_gdroop_{ldr_str,ldp_stp}）已实现 sense-
// reversal barrier + 全核同窗 di/dt 边沿，但其爆发臂是 NEON FMA/
// fmov 域；本件是其 GPR 域版本：barrier 对齐后全体 worker 同一微
// 时刻进入纯 C++ GPR 密集装载爆发（8 槽累加器 + unroll 8，底盘同
// 1/4 件），全核 GPR 装载电流同步步进——若 GPR 域 droop 边沿有独
// 立病灶，本件是它的检测器。
//
// 同步机制（fgd_barrier 语义照抄，纯 C++ 化）：std::atomic arrived/
// epoch sense-reversal；用户规格的 __builtin_ia32_pause() 是 x86 内
// 建不可用（0203 审阅建议 1），先例的 __asm__("yield") 违反本批纯
// C++ 纪律——自旋空转用 std::this_thread::yield()（调度器级让步，
// 等价语义）；131072 自旋粒度插 test_time_condition 超时 bail（防
// worker 缺位死锁，-n 1 退化为直通）。全核并发是本件的有效口径
// （-n 1 只验证退化路径不死锁）。
//
// 检测面：每轮爆发段尾 8 槽合并 Σ/⊕ 双金身比对；红时金身副本
// memcmp 判决字段（clean=在途实锤 / dirty=存储路，同 1/4 件）。
// 2MB 共享只读 buf（>L2 512KB → 跨 L2 驻留域，全核 L3 域同读）。
//
// 随机性：框架 RNG memset_random（时间播种，-s 可重放）——0203
// 审阅建议 3 采纳。TEST_LOOP N=周期数语义（1/4 件 v2 教训）。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "sandstone.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>

#if !defined(__aarch64__)
static int sgb_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(sync_gpr_burst, "pure-C++ all-core synchronized GPR burst (0203 deep-analysis discriminator arm 3/4): the droop-edge firing-condition hypothesis, GPR-domain version of the gdroop lineage — after a std::atomic sense-reversal barrier aligns every worker to the same microsecond, all cores step into a dense pure-C++ GPR load burst (8-slot accumulators + unroll 8, the 1/4 chassis) over a shared read-only 2MB buffer spanning the L2 residency domain; if the GPR domain has its own droop-edge lesion this is its detector; spin-wait is std::this_thread::yield (pure C++; the x86 __builtin_ia32_pause from the user spec and the asm yield of the gdroop precedent are both out of discipline), 131072-spin test_time_condition bail prevents worker-shortfall deadlock, -n 1 degenerates to pass-through; dual-evidence verify (sum+xor goldens, golden-copy memcmp verdict field); framework RNG; ZERO asm, ZERO NEON")
    .test_init = sgb_skip,
    .test_run = sgb_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t SGB_BUF_ELEMS = 1 << 18;         /* 2MB of uint64_t */
constexpr int     SGB_LOOP_N   = 16;              /* TEST_LOOP cycles per
                                                   * time check — N is CYCLES
                                                   * (1/4 lesson) */
}

struct SgbData {
    uint64_t *buf;
    uint64_t *golden_copy;
    uint64_t golden_sum;
    uint64_t golden_xor;
    /* sense-reversal barrier state (fgd_barrier semantics, verbatim):
     * shared across the worker THREADS of one child — the sandstone
     * fork model runs per-CPU workers inside one process. */
    std::atomic<uint32_t> arrived;
    std::atomic<uint32_t> epoch;
};

/* Sense-reversal barrier.  Returns false when the framework's time
 * budget ran out while waiting (caller stops cleanly); true after all
 * thread_count() workers have arrived.  -n 1 degenerates to an
 * immediate pass-through.  Spin idle = std::this_thread::yield()
 * (pure C++ discipline; asm "yield" of the gdroop precedent replaced). */
static bool sgb_barrier(struct test *test, struct SgbData *d,
                        uint32_t *my_epoch)
{
    const uint32_t total = (uint32_t)thread_count();
    if (total <= 1)
        return test_time_condition();

    uint32_t done = d->arrived.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (done == total) {
        d->arrived.store(0, std::memory_order_relaxed);
        d->epoch.store(*my_epoch + 1, std::memory_order_release);
        return true;
    }
    uint32_t spin = 0;
    while (d->epoch.load(std::memory_order_acquire) == *my_epoch) {
        if ((++spin & 131071u) == 0) {
            if (!test_time_condition(test))
                return false;      /* out of budget: bail, do not wedge */
        } else {
            std::this_thread::yield();
        }
    }
    return true;
}

static int sgb_init(struct test *test)
{
    auto *d = static_cast<SgbData *>(calloc(1, sizeof(SgbData)));
    if (!d)
        return EXIT_FAILURE;
    if (posix_memalign(reinterpret_cast<void **>(&d->buf), 64,
                       SGB_BUF_ELEMS * sizeof(uint64_t))
            || posix_memalign(reinterpret_cast<void **>(&d->golden_copy), 64,
                       SGB_BUF_ELEMS * sizeof(uint64_t))) {
        free(d->buf); free(d->golden_copy); free(d);
        return EXIT_FAILURE;
    }

    /* framework RNG (time-seeded, replayable via -s) */
    memset_random(d->buf, SGB_BUF_ELEMS * sizeof(uint64_t));
    memcpy(d->golden_copy, d->buf, SGB_BUF_ELEMS * sizeof(uint64_t));

    uint64_t s = 0, x = 0;
    for (size_t i = 0; i < SGB_BUF_ELEMS; ++i) {
        s += d->buf[i];
        x ^= d->buf[i];
    }
    d->golden_sum = s;
    d->golden_xor = x;
    new (&d->arrived) std::atomic<uint32_t>(0);
    new (&d->epoch) std::atomic<uint32_t>(0);
    test->data = d;
    return EXIT_SUCCESS;
}

static int sgb_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<SgbData *>(test->data);
    uint64_t round = 0;
    uint32_t my_epoch = 0;

    TEST_LOOP(test, SGB_LOOP_N) {
        /* align all workers to the same microsecond — the synchronized
         * di/dt edge is the point of this arm */
        if (!sgb_barrier(test, d, &my_epoch))
            return EXIT_SUCCESS;   /* time budget gone mid-barrier */

        /* BURST: dense pure-C++ GPR loads over the shared 2MB buffer */
        uint64_t s[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        uint64_t x[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        const uint64_t *p = d->buf;

#pragma GCC unroll 8
        for (size_t i = 0; i < SGB_BUF_ELEMS; i += 8) {
            s[0] += p[i + 0]; x[0] ^= p[i + 0];
            s[1] += p[i + 1]; x[1] ^= p[i + 1];
            s[2] += p[i + 2]; x[2] ^= p[i + 2];
            s[3] += p[i + 3]; x[3] ^= p[i + 3];
            s[4] += p[i + 4]; x[4] ^= p[i + 4];
            s[5] += p[i + 5]; x[5] ^= p[i + 5];
            s[6] += p[i + 6]; x[6] ^= p[i + 6];
            s[7] += p[i + 7]; x[7] ^= p[i + 7];
        }

        uint64_t ms = 0, mx = 0;
        for (int j = 0; j < 8; ++j) {
            ms += s[j];
            mx ^= x[j];
        }
        if (ms != d->golden_sum || mx != d->golden_xor) {
            const bool mem_clean = memcmp(d->buf, d->golden_copy,
                                          SGB_BUF_ELEMS * sizeof(uint64_t)) == 0;
            report_fail_msg("%s: synchronized GPR burst miscompare round=%lu "
                            "sum got=0x%016lx want=0x%016lx "
                            "xor got=0x%016lx want=0x%016lx "
                            "golden-copy memcmp %s — %s",
                            test->id, (unsigned long)round,
                            (unsigned long)ms, (unsigned long)d->golden_sum,
                            (unsigned long)mx, (unsigned long)d->golden_xor,
                            mem_clean ? "CLEAN" : "DIRTY",
                            mem_clean ? "IN-FLIGHT GPR ldr/ldp corruption "
                                        "(memory clean, registers wrong)"
                                      : "store/memory-path corruption");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int sgb_cleanup(struct test *test)
{
    auto *d = static_cast<SgbData *>(test->data);
    if (d) {
        free(d->buf);
        free(d->golden_copy);
        free(d);
    }
    return EXIT_SUCCESS;
}

DECLARE_TEST(sync_gpr_burst, "pure-C++ all-core synchronized GPR burst (0203 deep-analysis discriminator arm 3/4): the droop-edge firing-condition hypothesis, GPR-domain version of the gdroop lineage — after a std::atomic sense-reversal barrier aligns every worker to the same microsecond, all cores step into a dense pure-C++ GPR load burst (8-slot accumulators + unroll 8, the 1/4 chassis) over a shared read-only 2MB buffer spanning the L2 residency domain; if the GPR domain has its own droop-edge lesion this is its detector; spin-wait is std::this_thread::yield (pure C++; the x86 __builtin_ia32_pause from the user spec and the asm yield of the gdroop precedent are both out of discipline), 131072-spin test_time_condition bail prevents worker-shortfall deadlock, -n 1 degenerates to pass-through; dual-evidence verify (sum+xor goldens, golden-copy memcmp verdict field); framework RNG; ZERO asm, ZERO NEON")
    .test_init = sgb_init,
    .test_run = sgb_run,
    .test_cleanup = sgb_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
