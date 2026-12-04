/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_unaligned_v2 — 真非对齐向量载荷真覆盖版（supplement 批次 5/11）。
//
// 原假覆盖件：tests/cpu/atomic/atomic_simd_128_unaligned.cpp 与
// atomic_simd_256_unaligned.cpp —— 声称非对齐 SIMD 原子，代码级审计实锤
// 两重假：
// ① 假非对齐：struct alignas(16) { uint8_t padding[1]; uint8x16_t data; }
//   ——成员自然对齐使 padding 后编译器填 15 字节，data 实际落在结构体偏移
//   16（16B 对齐），注释"偏移 1 字节以确保非对齐"从未成立；真非对齐必须
//   raw char buf + 指针偏移（编译器无法把对齐"挤"回去——本件设计）。
// ② 多写者 seqlock 结构失效：每写者裸 fetch_add(1)×2 翻奇偶——两写者交
//   错时 A 的奇化被 B 的发布翻偶，读者在写临界区内看到偶版本（撕裂窗
//   不可见）；数据面靠"所有写者写同一 run-constant pattern"掩盖——撕裂
//   混叠在数据上也不可见。seqlock 退化为纯装饰。
//
// 本件真覆盖裁定（计划 Task 5 + 用户指令 2026-12-04：随机 NEON 数据）：
//   真非对齐：posix_memalign(64) 的 raw buf 内，128b 载荷 4 偏移梯度槽
//   {1,19,39,63}（mod 16 = {1,3,7,15}，计划偏移梯度；槽间距 ≥18B 互不
//   重叠——首版 {1,3,7,15} 原值 16B 载荷互相错位覆盖，epoch 一致窗内
//   确定性 mismatch，-n 1 首跑实锤）。256b 载荷（vst1q×2）槽 @161
//   （[161,193) 横跨 64B 行界——非对齐+跨行双属性）。
//   多写者协议：写侧 CAS 自旋锁互斥 + 锁内 seqlock 版本（奇化→写→发布
//   偶，版本步进 +2 恒偶序列——批次 3 教训）——Linux sysctl 的工程形态。
//   载荷：每 epoch 用框架 RNG（random64，per-thread 流，-s 可复现）
//   生成**随机 NEON 数据**——同址双副本：非对齐主槽 + 16B 对齐镜像槽，
//   读者双路 NEON 读（同指令、不同地址形态）在版本一致窗内逐位比对：
//   非对齐 LSU 路径与对齐路径其一坏（SDC/撕裂残留）→ 双 raw 直出报文。
//   随机数据让每一位都被随机值驱动（对比固定 pattern 的同值重复），
//   位翻转检出粒度 = 逐位。
//   读者三态判读（批次 3 纪律）：v0 偶 → 双路读 → v1==v0 才比对；版本
//   翻动窗丢弃（RETRY），一致窗内 mismatch 才是 BAD。
//
//   金身独立（#373 纪律）：镜像走对齐地址 + 同 NEON 指令——与被测的
//   非对齐地址形态构成判别对（地址路径是唯一差异变量）。
//
// 诚实 SKIP 门：无（无拓扑前提，任何 AArch64 主机可跑）。
// 对账在 cleanup 单消息打包；槽位索引空间 = cpu 号（批次 1 教训）；run
// 形参是线程号，自位置 sched_getcpu()；fracture 段语义与家族一致。
// 负载全 C++/intrinsics（yield/pause 提示 asm 除外——族习语）。
// G3 注入路径：写臂镜像槽单字节翻转 → 读者双路比对 BAD 点名（见提交实录）。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct AsuState {
    alignas(64) std::atomic<uint32_t> wlock;  // 写侧互斥锁（独立行）
    alignas(64) std::atomic<uint64_t> ver;     // seqlock 版本（独立行，恒偶发布）
    alignas(64) uint8_t buf[256];              // 载荷区（64B 对齐 raw buf）
    int         ncpu = 0;
    uint64_t   *writes = nullptr;             // per-cpu 写轮数
    uint64_t   *reads = nullptr;               // per-cpu 成功读轮数
    uint64_t   *bad_cnt = nullptr;             // per-cpu BAD 计数
};

// 128b 载荷槽（buf 内偏移）：主槽 {1,19,39,63}——真非对齐梯度
// （mod 16 = {1,3,7,15}）；镜像槽 {96,112,128,144}——16B 对齐（金身路径）。
constexpr int    ASU_N128 = 4;
constexpr size_t ASU_OFF128[ASU_N128]  = {1, 19, 39, 63};
constexpr size_t ASU_MIR128[ASU_N128] = {96, 112, 128, 144};
// 256b 载荷槽：主 @161（[161,193) 横跨 64B 行界）；镜像 @208（对齐）。
constexpr size_t ASU_OFF256 = 161;
constexpr size_t ASU_MIR256 = 208;

} // namespace

static int asu_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new AsuState();
    st->wlock.store(0, std::memory_order_relaxed);
    st->ver.store(0, std::memory_order_relaxed);
    memset(st->buf, 0, sizeof(st->buf));
    st->ncpu = ncpu;
    st->writes = new uint64_t[ncpu]();
    st->reads = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int asu_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<AsuState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t w = 0, r = 0, bad = 0;
    do {
        // 写臂：非阻塞抢锁（一次 CAS），抢到发布一轮随机载荷——每槽双副本
        // （非对齐主 + 对齐镜像），框架 RNG 生成（per-thread 流，-s 复现）。
        uint32_t expected = 0;
        if (st->wlock.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t ep0 = st->ver.load(std::memory_order_relaxed);
            st->ver.store(ep0 + 1, std::memory_order_release); // 奇化
            std::atomic_thread_fence(std::memory_order_release);
            uint8_t tmp[32];
            for (int k = 0; k < ASU_N128; ++k) {
                uint64_t w0 = random64(), w1 = random64();
                memcpy(tmp, &w0, 8);
                memcpy(tmp + 8, &w1, 8);            // 16B 随机载荷
                uint8x16_t v = vld1q_u8(tmp);
                vst1q_u8(st->buf + ASU_OFF128[k], v);  // 非对齐写（主）
                vst1q_u8(st->buf + ASU_MIR128[k], v);  // 对齐写（镜像）
            }
            for (int i = 0; i < 4; ++i) {
                uint64_t x = random64();
                memcpy(tmp + 8 * i, &x, 8);          // 32B 随机载荷
            }
            uint8x16_t v0 = vld1q_u8(tmp);
            uint8x16_t v1 = vld1q_u8(tmp + 16);
            vst1q_u8(st->buf + ASU_OFF256, v0);       // 非对齐写（主，1/2）
            vst1q_u8(st->buf + ASU_OFF256 + 16, v1);  // 非对齐写（主，2/2）
            vst1q_u8(st->buf + ASU_MIR256, v0);       // 对齐写（镜像，1/2）
            vst1q_u8(st->buf + ASU_MIR256 + 16, v1);  // 对齐写（镜像，2/2）
            std::atomic_thread_fence(std::memory_order_release);
            st->ver.store(ep0 + 2, std::memory_order_release); // 发布偶
            st->wlock.store(0, std::memory_order_release);
            ++w;
        }

        // 读臂：无锁 seqlock 三态（批次 3 判序纪律）——v0 偶 → 双路 NEON 读
        // （非对齐主 + 对齐镜像，同指令不同地址形态）→ v1==v0 才逐位比对：
        // 一致窗内两路不等 = 非对齐路径/对齐路径其一坏（SDC 面），双 raw 直出。
        uint64_t v0 = st->ver.load(std::memory_order_acquire);
        if ((v0 & 1) == 0) {
            int bad_slot = -1;             // 0..3=128b 槽，-2=256b 槽，-1=全过
            uint8_t rawA[32], rawB[32];
            for (int k = 0; k < ASU_N128; ++k) {
                vst1q_u8(rawA, vld1q_u8(st->buf + ASU_OFF128[k]));
                vst1q_u8(rawB, vld1q_u8(st->buf + ASU_MIR128[k]));
                if (memcmp(rawA, rawB, 16) != 0) {
                    bad_slot = k;
                    break;
                }
            }
            if (bad_slot < 0) {
                vst1q_u8(rawA, vld1q_u8(st->buf + ASU_OFF256));
                vst1q_u8(rawA + 16, vld1q_u8(st->buf + ASU_OFF256 + 16));
                vst1q_u8(rawB, vld1q_u8(st->buf + ASU_MIR256));
                vst1q_u8(rawB + 16, vld1q_u8(st->buf + ASU_MIR256 + 16));
                if (memcmp(rawA, rawB, 32) != 0)
                    bad_slot = -2;
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t v1 = st->ver.load(std::memory_order_acquire);
            if (v0 != v1) {
                // RETRY：版本已翻（读者落在写临界区），干净丢弃不计数。
            } else if (bad_slot != -1) {
                // 哨兵 -1 = 全部槽匹配（首版条件 >=-2 把 -1 误放进本分支，
                // memcmp==0 却报 mismatch——hex dump 全同实证，2026-12-04）。
                ++bad;
                size_t off = (bad_slot < 0) ? ASU_OFF256 : ASU_OFF128[bad_slot];
                size_t mir = (bad_slot < 0) ? ASU_MIR256 : ASU_MIR128[bad_slot];
                size_t len = (bad_slot < 0) ? 32 : 16;
                char ra[72], rb[72];
                for (size_t i = 0; i < len; ++i)
                    snprintf(ra + i * 2, 3, "%02x", rawA[i]);
                for (size_t i = 0; i < len; ++i)
                    snprintf(rb + i * 2, 3, "%02x", rawB[i]);
                report_fail_msg(
                    "atomic_simd_unaligned_v2: %db slot main@buf+%zu (unaligned "
                    "NEON%s) vs mirror@buf+%zu (aligned NEON) mismatch at "
                    "epoch %llu: main=%s mirror=%s — the unaligned and aligned "
                    "read paths disagree bit-wise (SDC/tear residue in the "
                    "version-consistent window)",
                    (int)len, off,
                    bad_slot < 0 ? ", crosses the 64B line" : "", mir,
                    (unsigned long long)v0, ra, rb);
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

static int asu_finish(struct test *test)
{
    auto *st = static_cast<AsuState *>(test->data);

    uint64_t tw = 0, tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tw += st->writes[c];
        tr += st->reads[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        // BAD 报文已在 run 内点名（寄存器直出纪律）；防御性记账核对。
        report_fail_msg("atomic_simd_unaligned_v2: %llu bad rounds survived "
                        "to cleanup (global writes=%llu reads=%llu)",
                        (unsigned long long)tb, (unsigned long long)tw,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tw == 0 && tr == 0) {
        report_fail_msg("atomic_simd_unaligned_v2: no write or read rounds at "
                        "all (all workers failed the lock? global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->writes;
    delete[] st->reads;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_simd_unaligned_v2,
             "Truly-unaligned random NEON payload, dual-path cross-check "
             "(REAL replacement for the nominal atomic_simd_{128,256}_unaligned: "
             "struct-member natural alignment kept data at offset 16 despite "
             "the padding[1] comment, and bare per-writer fetch_add(1)x2 "
             "broke the odd/even invariant across writers): raw 64B-aligned "
             "buffer, 128b slots at offsets {1,19,39,63} (mod 16 = the "
             "{1,3,7,15} gradient) plus a 256b slot at 161 crossing the 64B "
             "line; every epoch publishes framework-RNG random data to "
             "unaligned-main AND aligned-mirror copies, readers do "
             "dual-path NEON reads and compare bit-wise inside the "
             "version-consistent seqlock window (ARM64)")
    .test_init = asu_init,
    .test_run = asu_run,
    .test_cleanup = asu_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
