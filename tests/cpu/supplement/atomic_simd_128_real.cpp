/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_128_real — atomic_simd_128 的同负载真覆盖版
// （supplement_real U8，旧件 tests/cpu/atomic/atomic_simd_128.cpp）。
//
// 保留的负载（与旧件逐项相同）：seqlock 版本对（fetch_add 进/出）+
// 128b 载荷读写 + 读出与 pattern 的位比对（旧件 __int128 比较语义→
// 本版 16B memcmp）+ 重试循环（s1!=s2||奇）。
// 修正的覆盖：旧件数据成员 std::atomic<__int128>——GCC/AArch64 下降
// 为 ldxp/stxp GPR 寄存器对，载荷从不经过 NEON 通路（"SIMD 128"名义
// 零覆盖）→ 本版载荷走 vst1q_u8/vld1q_u8（NEON 寄存器 q0 通路）+
// 写侧 CAS 互斥（旧件多写者裸 fetch_add 互踩——批次 5 教训）+
// pattern 值框架 RNG 随机（旧 run-constant 机制保留）。
//
// 与批次 6 atomic_simd_128_neon 的分工：后者是标量金身互检新设计，
// 本版保留旧件 seqlock+pattern 负载形态。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct A1State {
    alignas(64) std::atomic<uint32_t> wlock;
    alignas(64) std::atomic<uint64_t> seq;      // 旧件 seqlock
    alignas(64) uint8_t data[16];               // 16B 对齐载荷槽
    uint8x16_t pattern;                          // run-constant 随机
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int a1_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new A1State();
    st->wlock.store(0, std::memory_order_relaxed);
    st->seq.store(0, std::memory_order_relaxed);
    memset(st->data, 0, 16);
    uint8_t tmp[16];
    for (int i = 0; i < 2; ++i) {
        uint64_t x = random64();
        memcpy(tmp + 8 * i, &x, 8);
    }
    st->pattern = vld1q_u8(tmp);
    vst1q_u8(st->data, st->pattern);   // 初始即已发布一致态（批次 3 教训）
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int a1_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<A1State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 写臂（旧 seqlock 版本对负载；修正：CAS 互斥 + +2 恒偶 +
        // vst1q NEON 通路）。
        uint32_t expected = 0;
        if (st->wlock.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t s0 = st->seq.load(std::memory_order_relaxed);
            st->seq.store(s0 + 1, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            vst1q_u8(st->data, st->pattern);      // NEON 载荷写
            std::atomic_thread_fence(std::memory_order_release);
            st->seq.store(s0 + 2, std::memory_order_release);
            st->wlock.store(0, std::memory_order_release);
        }

        // 读臂（旧负载：版本对 + 载荷读 + pattern 比对 + 重试循环）。
        uint64_t s1, s2;
        bool ok = true;
        do {
            s1 = st->seq.load(std::memory_order_acquire);
            if (s1 & 1)
                continue;
            uint8_t rd[16];
            vst1q_u8(rd, vld1q_u8(st->data));     // NEON 载荷读
            uint8_t want[16];
            vst1q_u8(want, st->pattern);
            ok = (memcmp(rd, want, 16) == 0);
            s2 = st->seq.load(std::memory_order_acquire);
        } while (s1 != s2 || (s1 & 1));
        if (!ok) {
            ++bad;
            report_fail_msg("atomic_simd_128_real: NEON payload != "
                            "pattern in the version-consistent window "
                            "(cpu %d)", self_cpu);
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int a1_finish(struct test *test)
{
    auto *st = static_cast<A1State *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("atomic_simd_128_real: %llu bad rounds survived "
                        "to cleanup (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("atomic_simd_128_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_simd_128_real,
             "NEON-datapath 128b payload under seqlock, REAL-LOAD port of "
             "the nominal atomic_simd_128 (whose std::atomic<__int128> "
             "lowers to ldxp/stxp GPR pairs so the payload never touches "
             "the NEON datapath): the original version-pair + payload "
             "write/read + pattern-compare + retry load is kept; fixes = "
             "vst1q/vld1q NEON datapath, CAS writer lock with even-only "
             "+2 publish, framework-RNG random pattern (ARM64)")
    .test_init = a1_init,
    .test_run = a1_run,
    .test_cleanup = a1_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
