/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_128_neon — 真 NEON 128b 载荷原子面真覆盖版（supplement 批次 6/11）。
//
// 原假覆盖件：tests/cpu/atomic/atomic_simd_128.cpp —— 声称 "Atomic 128-bit
// SIMD access"，代码级审计实锤：数据成员是 std::atomic<__int128>，其
// load/store 在 GCC/AArch64 上走 libatomic 的 ldxp/stxp **GPR 寄存器对**
// （x0/x1），载荷从不经过 NEON 寄存器与向量数据通路——128b SIMD 载荷面
// 零覆盖；seqlock 裸 fetch_add(1)×2 多写者互踩（批次 5 同款结构缺陷）；
// run-constant pattern 使撕裂在数据上不可见。
//
// 本件真覆盖裁定（计划 Task 6 + 用户指令 2026-12-04：随机 NEON 数据）：
//   真 NEON 载荷通路：16B 对齐主槽，写者 vst1q_u8、读者 vld1q_u8——128b
//   载荷真正走 NEON 寄存器（q0），与原假件的 GPR 对构成"载荷域判别对"。
//   标量金身（#373 纪律）：同数据写 u64[2] 标量镜像槽（独立缓存行），
//   读者标量 load（ldr 8B×2）作金身——NEON 读 vs 标量读双路比对，同一
//   数据、两条执行通路，NEON 路径坏（SDC/位翻转）由标量路当场点名。
//   随机载荷：每 epoch 框架 RNG（random64×2，per-thread 流，-s 复现）
//   生成 16B 随机数据——每一位被随机值驱动（对比 run-constant 同值）。
//   单写者轮流：CAS 认领写者位，每轮写完即释放（写权轮换——区别于批次
//   5 的持锁多写者，本件压力集中在写权空窗的跨核载荷可见性）。
//   seqlock 版本步进 +2 恒偶序列（批次 3 教训）；读者三态判读（v0 偶 →
//   双路读 → v1==v0 才比对；版本翻动 RETRY，一致窗 mismatch 才 BAD）。
//
// 诚实 SKIP 门：无（无拓扑前提）。对账在 cleanup 单消息打包；槽位索引
// 空间 = cpu 号（批次 1 教训）；run 形参是线程号，自位置 sched_getcpu()；
// fracture 段语义与家族一致。负载全 C++/intrinsics（yield 提示 asm 除外）。
// G3 注入路径：写臂 NEON 主槽位翻转 → 读者 NEON vs 标量比对 BAD 点名。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct AnState {
    alignas(64) std::atomic<uint32_t> claim;  // 写权（0=空闲 1=持有，轮换）
    alignas(64) std::atomic<uint64_t> ver;    // seqlock 版本（恒偶发布）
    alignas(64) uint8_t main16[16];            // NEON 主槽（16B 对齐，被测面）
    alignas(64) uint8_t mir16[16];             // 标量金身槽（独立行）
    int         ncpu = 0;
    uint64_t   *writes = nullptr;
    uint64_t   *reads = nullptr;
    uint64_t   *bad_cnt = nullptr;
};

} // namespace

static int an_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new AnState();
    st->claim.store(0, std::memory_order_relaxed);
    st->ver.store(0, std::memory_order_relaxed);
    memset(st->main16, 0, 16);
    memset(st->mir16, 0, 16);
    st->ncpu = ncpu;
    st->writes = new uint64_t[ncpu]();
    st->reads = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int an_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<AnState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t w = 0, r = 0, bad = 0;
    do {
        // 写臂：CAS 认领写权（轮流），随机 16B 双路发布（NEON 主 + 标量镜像）。
        uint32_t expected = 0;
        if (st->claim.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t ep0 = st->ver.load(std::memory_order_relaxed);
            st->ver.store(ep0 + 1, std::memory_order_release); // 奇化
            std::atomic_thread_fence(std::memory_order_release);
            uint8_t tmp[16];
            uint64_t lo = random64(), hi = random64();          // 随机载荷
            memcpy(tmp, &lo, 8);
            memcpy(tmp + 8, &hi, 8);
            vst1q_u8(st->main16, vld1q_u8(tmp));   // NEON 写（被测载荷通路）
            memcpy(st->mir16, tmp, 16);            // 标量写（金身镜像）
            std::atomic_thread_fence(std::memory_order_release);
            st->ver.store(ep0 + 2, std::memory_order_release); // 发布偶
            st->claim.store(0, std::memory_order_release);      // 释放写权
            ++w;
        }

        // 读臂：无锁三态——v0 偶 → NEON 读主槽 + 标量读金身 → v1==v0 才比对。
        uint64_t v0 = st->ver.load(std::memory_order_acquire);
        if ((v0 & 1) == 0) {
            uint8_t neon[16];
            vst1q_u8(neon, vld1q_u8(st->main16));  // NEON 读（被测面）
            uint8_t scal[16];
            memcpy(scal, st->mir16, 16);             // 标量读（金身）
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t v1 = st->ver.load(std::memory_order_acquire);
            if (v0 != v1) {
                // RETRY：版本已翻（写临界区），干净丢弃。
            } else if (memcmp(neon, scal, 16) != 0) {
                ++bad;
                char ns[36], ss[36];
                for (int i = 0; i < 16; ++i)
                    snprintf(ns + i * 2, 3, "%02x", neon[i]);
                for (int i = 0; i < 16; ++i)
                    snprintf(ss + i * 2, 3, "%02x", scal[i]);
                report_fail_msg(
                    "atomic_simd_128_neon: NEON 16B payload vs scalar golden "
                    "mirror mismatch at epoch %llu: neon=%s scalar=%s — the "
                    "128b NEON datapath disagrees with the scalar path on the "
                    "same random data (SDC/tear residue in the "
                    "version-consistent window)",
                    (unsigned long long)v0, ns, ss);
            } else {
                ++r; // 版本一致窗内的完整读
            }
        }
    } while (test_time_condition(test));

    st->writes[self_cpu] += w;
    st->reads[self_cpu] += r;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int an_finish(struct test *test)
{
    auto *st = static_cast<AnState *>(test->data);

    uint64_t tw = 0, tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tw += st->writes[c];
        tr += st->reads[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("atomic_simd_128_neon: %llu bad rounds survived to "
                        "cleanup (global writes=%llu reads=%llu)",
                        (unsigned long long)tb, (unsigned long long)tw,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tw == 0 && tr == 0) {
        report_fail_msg("atomic_simd_128_neon: no write or read rounds at all "
                        "(claim CAS never won? global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->writes;
    delete[] st->reads;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_simd_128_neon,
             "True NEON-datapath 128b payload with scalar golden mirror (REAL "
             "replacement for the nominal atomic_simd_128, whose "
             "std::atomic<__int128> lowers to ldxp/stxp GPR pairs so the "
             "payload never touches the NEON datapath): 16B aligned slot "
             "written via vst1q_u8 / read via vld1q_u8 with a same-data "
             "u64[2] scalar mirror as the independent golden path, per-epoch "
             "framework-RNG random payload, rotating single writer (CAS "
             "claim, released each round), seqlock with even-only publish "
             "(+2 step) and lock-free three-state readers (ARM64)")
    .test_init = an_init,
    .test_run = an_run,
    .test_cleanup = an_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
