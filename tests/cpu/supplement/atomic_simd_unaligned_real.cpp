/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_unaligned_real — atomic_simd_{128,256}_unaligned 的同负载
// 真覆盖版（supplement_real U7，一文件双测试；旧件 tests/cpu/atomic/
// atomic_simd_{128,256}_unaligned.cpp）。
//
// 保留的负载（与旧件逐项相同）：seqlock 版本对（fetch_add 进/出）+
// 128b/256b NEON 载荷 vst1q_u8/vld1q_u8 读写 + 读出与 pattern 的
// 逐 lane 比对（vceqq 全 FF 判定）+ 重读循环（s1!=s2||奇 → 重试）。
// 修正的覆盖（两重假→两修）：
// ① 假非对齐（结构体成员自然对齐使 data 落偏移 16）→ raw 64B 对齐
//   buf + 真指针偏移：128b 槽 {1,19,39,63}（mod16 梯度，槽间防重叠）、
//   256b 槽 @161（[161,193) 横跨 64B 行界）；
// ② 多写者裸 fetch_add(1)×2 互相翻奇偶（撕裂窗不可见）→ 写侧 CAS 互斥
//   + 锁内版本对（奇化→写→发布偶，+2 恒偶——批次 3 教训）。
// pattern：保留旧件 run-constant 机制（init 一次生成）但值取框架 RNG
// 随机（随机数据驱动每一位——两全：负载形态保留 + 随机化）。
//
// 与批次 5 atomic_simd_unaligned_v2 的分工：后者是随机双副本互检新设计，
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

struct AuState {
    int      width = 128;             // 128 / 256
    alignas(64) std::atomic<uint32_t> wlock;   // 写侧互斥（修正②）
    alignas(64) std::atomic<uint64_t> seq;     // seqlock 版本（旧负载）
    alignas(64) uint8_t buf[256];              // raw 缓冲（修正①）
    uint8x16_t pattern[2];            // run-constant 随机 pattern（旧机制）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

constexpr size_t AU_OFF128[4] = {1, 19, 39, 63};   // 128b 真非对齐梯度
constexpr size_t AU_OFF256 = 161;                   // 256b 跨行槽

} // namespace

static int au_init_common(struct test *test, int width)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new AuState();
    st->width = width;
    st->wlock.store(0, std::memory_order_relaxed);
    st->seq.store(0, std::memory_order_relaxed);
    memset(st->buf, 0, sizeof(st->buf));
    // 旧件 H10' pattern 机制保留（run-constant），值改框架 RNG 随机。
    for (int q = 0; q < 2; ++q) {
        uint8_t tmp[16];
        for (int i = 0; i < 2; ++i) {
            uint64_t x = random64();
            memcpy(tmp + 8 * i, &x, 8);
        }
        st->pattern[q] = vld1q_u8(tmp);
    }
    // 初始即已发布一致态（批次 3 教训：全零载荷 + 随机 pattern 在首个
    // 写者发布前被读者在版本一致窗读到 → 假 BAD，2026-12-05 全核门
    // 4.8% 实录）：预写 pattern 到槽。
    if (st->width == 256) {
        vst1q_u8(st->buf + AU_OFF256, st->pattern[0]);
        vst1q_u8(st->buf + AU_OFF256 + 16, st->pattern[1]);
    } else {
        for (int k = 0; k < 4; ++k)
            vst1q_u8(st->buf + AU_OFF128[k], st->pattern[0]);
    }

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int au_init128(struct test *t) { return au_init_common(t, 128); }
static int au_init256(struct test *t) { return au_init_common(t, 256); }

static int au_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<AuState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    const bool wide = (st->width == 256);
    uint64_t rounds = 0, bad = 0;
    do {
        // 写臂（旧负载：版本对 + 载荷写 + pattern；修正②：CAS 互斥
        // 且版本 +2 恒偶）。
        uint32_t expected = 0;
        if (st->wlock.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t s0 = st->seq.load(std::memory_order_relaxed);
            st->seq.store(s0 + 1, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            if (wide) {
                // 256b = 2×16B pattern（槽 @161 跨行）。
                vst1q_u8(st->buf + AU_OFF256, st->pattern[0]);
                vst1q_u8(st->buf + AU_OFF256 + 16, st->pattern[1]);
            } else {
                // 128b 四梯度槽各写 16B pattern[0]。
                for (int k = 0; k < 4; ++k)
                    vst1q_u8(st->buf + AU_OFF128[k], st->pattern[0]);
            }
            std::atomic_thread_fence(std::memory_order_release);
            st->seq.store(s0 + 2, std::memory_order_release);
            st->wlock.store(0, std::memory_order_release);
        }

        // 读臂（旧负载逐项：版本对读取 + vld1q + vceqq 全 FF 比对 +
        // s1!=s2||奇 重试循环——128/256 宽度按件）。
        uint64_t s1, s2;
        bool ok_all;
        do {
            s1 = st->seq.load(std::memory_order_acquire);
            if (s1 & 1)
                continue;                       // 奇：重试（旧件循环条件）
            ok_all = true;
            if (wide) {
                uint8x16_t v0 = vld1q_u8(st->buf + AU_OFF256);
                uint8x16_t v1 = vld1q_u8(st->buf + AU_OFF256 + 16);
                uint8x16_t c0 = vceqq_u8(v0, st->pattern[0]);
                uint8x16_t c1 = vceqq_u8(v1, st->pattern[1]);
                if (vminvq_u32(vreinterpretq_u32_u8(c0)) != ~0u ||
                    vminvq_u32(vreinterpretq_u32_u8(c1)) != ~0u)
                    ok_all = false;
            } else {
                for (int k = 0; k < 4 && ok_all; ++k) {
                    uint8x16_t v = vld1q_u8(st->buf + AU_OFF128[k]);
                    uint8x16_t c = vceqq_u8(v, st->pattern[0]);
                    if (vminvq_u32(vreinterpretq_u32_u8(c)) != ~0u)
                        ok_all = false;
                }
            }
            s2 = st->seq.load(std::memory_order_acquire);
        } while (s1 != s2 || (s1 & 1));
        if (!ok_all) {
            ++bad;
            report_fail_msg("atomic_simd_unaligned_real(%db): payload "
                            "mismatch vs the run-constant random pattern "
                            "in the version-consistent window (cpu %d)",
                            st->width, self_cpu);
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int au_finish(struct test *test)
{
    auto *st = static_cast<AuState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("atomic_simd_unaligned_real(%db): %llu bad rounds "
                        "survived to cleanup (global rounds=%llu)",
                        st->width, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("atomic_simd_unaligned_real(%db): no rounds at all",
                        st->width);
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_simd_128_unaligned_real,
             "Truly-unaligned 128b NEON payload under seqlock, REAL-LOAD "
             "port of the nominal atomic_simd_128_unaligned (struct-member "
             "natural alignment kept data at offset 16 despite the "
             "padding[1] comment; bare per-writer fetch_add(1)x2 broke "
             "odd/even): the original version-pair + vst1q/vld1q payload "
             "+ pattern-compare + retry-loop load is kept; fixes = raw "
             "pointer offsets {1,19,39,63} and a CAS writer lock with "
             "even-only +2 publish; the run-constant pattern mechanism "
             "is kept with framework-RNG random values (ARM64)")
    .test_init = au_init128,
    .test_run = au_run,
    .test_cleanup = au_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(atomic_simd_256_unaligned_real,
             "Truly-unaligned 256b NEON payload (crossing the 64B line at "
             "offset 161) under the same REAL-LOAD port of the nominal "
             "atomic_simd_256_unaligned (ARM64)")
    .test_init = au_init256,
    .test_run = au_run,
    .test_cleanup = au_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
