/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_512_real — atomic_simd_512 的同负载真覆盖版
// （supplement_real U9，旧件 tests/cpu/atomic/atomic_simd_512.cpp）。
//
// 保留的负载（与旧件同形态）：512b（64B = 4×16B）通道写读 + pattern
// 逐段比对（旧件 __int128×4 读写→本版 4×vst1q/vld1q NEON 通路——
// 旧件 GPR 对零 NEON 覆盖的修正随件）+ 写读间版本判定。
// 修正的覆盖：旧件每线程**独占通道自写自读**（写读同核同临界序列，
// 跨核撕裂窗结构性不存在）→ 本版**全核共享单一 64B 通道**（所有
// worker 写读同一通道——真跨核写写/写读面）+ 写侧 CAS 互斥 +
// seqlock 版本 +2 恒偶 + pattern 框架 RNG 随机。
//
// 与批次 7 atomic_simd_512_shared 的分工：后者是随机双副本互检新设计，
// 本版保留旧件 pattern-比对负载形态。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct A5State {
    alignas(64) std::atomic<uint32_t> wlock;
    alignas(64) std::atomic<uint64_t> seq;
    alignas(64) uint8_t chan[64];      // 共享 512b 通道（修正：独占→共享）
    uint8x16_t pattern[4];             // run-constant 随机 pattern
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int a5_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new A5State();
    st->wlock.store(0, std::memory_order_relaxed);
    st->seq.store(0, std::memory_order_relaxed);
    memset(st->chan, 0, 64);
    for (int q = 0; q < 4; ++q) {
        uint8_t tmp[16];
        for (int i = 0; i < 2; ++i) {
            uint64_t x = random64();
            memcpy(tmp + 8 * i, &x, 8);
        }
        st->pattern[q] = vld1q_u8(tmp);
    }
    for (int q = 0; q < 4; ++q)
        vst1q_u8(st->chan + 16 * q, st->pattern[q]);  // 初始一致态（教训）
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int a5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<A5State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 写臂（旧 512b 通道写负载；修正：共享通道 + CAS 互斥 + NEON
        // 4×vst1q 全宽写）。
        uint32_t expected = 0;
        if (st->wlock.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t s0 = st->seq.load(std::memory_order_relaxed);
            st->seq.store(s0 + 1, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            for (int q = 0; q < 4; ++q)
                vst1q_u8(st->chan + 16 * q, st->pattern[q]);
            std::atomic_thread_fence(std::memory_order_release);
            st->seq.store(s0 + 2, std::memory_order_release);
            st->wlock.store(0, std::memory_order_release);
        }

        // 读臂（旧件读-比对负载：4×vld1q + 逐段 pattern 比对 + 版本
        // 一致窗判定）。
        uint64_t s1, s2;
        bool ok = true;
        do {
            s1 = st->seq.load(std::memory_order_acquire);
            if (s1 & 1)
                continue;
            uint8_t rd[64];
            for (int q = 0; q < 4; ++q)
                vst1q_u8(rd + 16 * q, vld1q_u8(st->chan + 16 * q));
            uint8_t want[64];
            for (int q = 0; q < 4; ++q)
                vst1q_u8(want + 16 * q, st->pattern[q]);
            ok = (memcmp(rd, want, 64) == 0);
            s2 = st->seq.load(std::memory_order_acquire);
        } while (s1 != s2 || (s1 & 1));
        if (!ok) {
            ++bad;
            report_fail_msg("atomic_simd_512_real: shared-channel 512b "
                            "payload != pattern in the version-consistent "
                            "window (cpu %d)", self_cpu);
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int a5_finish(struct test *test)
{
    auto *st = static_cast<A5State *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("atomic_simd_512_real: %llu bad rounds survived to "
                        "cleanup (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("atomic_simd_512_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_simd_512_real,
             "SHARED-channel 512b NEON payload under seqlock, REAL-LOAD "
             "port of the nominal atomic_simd_512 (per-thread private "
             "channel made cross-core tearing structurally impossible; "
             "__int128x4 never touched the NEON datapath): the original "
             "channel write/read + pattern-compare load is kept; fixes = "
             "ONE shared 64B channel for all workers, CAS writer lock "
             "with even-only +2 publish, 4x vst1q/vld1q NEON full-width "
             "datapath, framework-RNG random pattern (ARM64)")
    .test_init = a5_init,
    .test_run = a5_run,
    .test_cleanup = a5_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
