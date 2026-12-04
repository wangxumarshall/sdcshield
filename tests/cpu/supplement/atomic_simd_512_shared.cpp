/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_simd_512_shared — 512b 共享通道撕裂检测真覆盖版（supplement 批次 7/11）。
//
// 原假覆盖件：tests/cpu/atomic/atomic_simd_512.cpp —— 声称 512b 原子，
// 代码级审计实锤：每线程独占 64B 通道**自写自读**——写与读在同一核同一
// 临界序列内，跨核撕裂窗口（另一核在写入中途读、或两核并发写同一通道）
// 结构性不存在；且 std::atomic<__int128>×4 或 memcpy 载荷从不走 NEON
// 数据通路（批次 6 同款 GPR 对问题）。512b 共享面零覆盖。
//
// 本件真覆盖裁定（计划 Task 7 + 用户指令 2026-12-04：随机 NEON 数据）：
//   全核共享单通道：**所有 worker 读写同一个 64B 通道**（512b = 4×16B，
//   vst1q×4 连续全宽写——撕裂窗横跨整行，是 16B 槽（批次 5）的 4 倍长）；
//   写侧协议：CAS 自旋锁互斥 + 锁内 seqlock（计划原文"fetch_add 认领
//   epoch"在多写者下会重蹈原假件奇偶互踩——批次 5 实录的同一缺陷，故
//   沿用锁内 seqlock +2 恒偶的已验证工程形态，头注披露此偏离）。
//   随机载荷：每 epoch 框架 RNG 生成 64B 随机数据（random64×8）双副本
//   ——主通道 + 对齐镜像通道（独立缓存行），读者双路 4×vld1q 读，
//   版本一致窗内逐位比对：任一路坏（跨核撕裂残留/SDC 位翻转）→ 报文
//   直出 epoch / 首差 lane / 双 raw。
//   读者三态判读（批次 3 纪律）：v0 偶 → 双路读 → v1==v0 才比对；版本
//   翻动 RETRY 干净丢弃。
//
// 诚实 SKIP 门：无（无拓扑前提）。对账在 cleanup 单消息打包；槽位索引
// 空间 = cpu 号（批次 1 教训）；run 形参是线程号，自位置
// sched_getcpu()；fracture 段语义与家族一致。负载全 C++/intrinsics
// （yield 提示 asm 除外——族习语）。
// G3 注入路径：写臂主通道 512b 中段 lane 翻转 → 读者双路比对 BAD 直出
// epoch/lane/raw（见台账实录）。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct As5State {
    alignas(64) std::atomic<uint32_t> wlock;  // 写侧互斥锁（独立行）
    alignas(64) std::atomic<uint64_t> ver;    // seqlock 版本（恒偶发布）
    alignas(64) uint8_t chan[64];              // 512b 共享主通道（64B 对齐）
    alignas(64) uint8_t mirror[64];            // 对齐镜像通道（独立行）
    int         ncpu = 0;
    uint64_t   *writes = nullptr;
    uint64_t   *reads = nullptr;
    uint64_t   *bad_cnt = nullptr;
};

} // namespace

static int as5_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new As5State();
    st->wlock.store(0, std::memory_order_relaxed);
    st->ver.store(0, std::memory_order_relaxed);
    memset(st->chan, 0, 64);
    memset(st->mirror, 0, 64);
    st->ncpu = ncpu;
    st->writes = new uint64_t[ncpu]();
    st->reads = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int as5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<As5State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t w = 0, r = 0, bad = 0;
    do {
        // 写臂：非阻塞抢锁，随机 64B 全宽发布——4×vst1q 连续写主通道
        // （512b 撕裂窗）+ 同数据写镜像通道（金身双副本）。
        uint32_t expected = 0;
        if (st->wlock.compare_exchange_strong(expected, 1,
                                               std::memory_order_acquire)) {
            uint64_t ep0 = st->ver.load(std::memory_order_relaxed);
            st->ver.store(ep0 + 1, std::memory_order_release); // 奇化
            std::atomic_thread_fence(std::memory_order_release);
            uint8_t tmp[64];
            for (int i = 0; i < 8; ++i) {
                uint64_t x = random64();                       // 随机 64B 载荷
                memcpy(tmp + 8 * i, &x, 8);
            }
            for (int q = 0; q < 4; ++q) {
                uint8x16_t v = vld1q_u8(tmp + 16 * q);
                vst1q_u8(st->chan + 16 * q, v);      // 主通道全宽写（4 连发）
                vst1q_u8(st->mirror + 16 * q, v);     // 镜像同步写
            }
            std::atomic_thread_fence(std::memory_order_release);
            st->ver.store(ep0 + 2, std::memory_order_release); // 发布偶
            st->wlock.store(0, std::memory_order_release);
            ++w;
        }

        // 读臂：无锁三态——v0 偶 → 双路 4×vld1q 读 → v1==v0 才逐位比对；
        // 首差 lane 直出（报文纪律：epoch/lane/raw/expected）。
        uint64_t v0 = st->ver.load(std::memory_order_acquire);
        if ((v0 & 1) == 0) {
            uint8_t rawA[64], rawB[64];
            for (int q = 0; q < 4; ++q) {
                vst1q_u8(rawA + 16 * q, vld1q_u8(st->chan + 16 * q));
                vst1q_u8(rawB + 16 * q, vld1q_u8(st->mirror + 16 * q));
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t v1 = st->ver.load(std::memory_order_acquire);
            if (v0 != v1) {
                // RETRY：版本已翻（读者落在写临界区），干净丢弃不计数。
            } else {
                int lane = -1;
                for (int i = 0; i < 64; ++i)
                    if (rawA[i] != rawB[i]) {
                        lane = i;
                        break;
                    }
                if (lane >= 0) {
                    ++bad;
                    char ra[136], rb[136];
                    for (int i = 0; i < 64; ++i)
                        snprintf(ra + i * 2, 3, "%02x", rawA[i]);
                    for (int i = 0; i < 64; ++i)
                        snprintf(rb + i * 2, 3, "%02x", rawB[i]);
                    report_fail_msg(
                        "atomic_simd_512_shared: shared 512b channel "
                        "main vs mirror mismatch at epoch %llu, first "
                        "differing lane %d (byte %d/64): main=%s... "
                        "mirror=%s... — the two 64B copies of the same "
                        "random payload disagree (cross-core tear residue "
                        "or bit flip in the version-consistent window)",
                        (unsigned long long)v0, lane, lane, ra, rb);
                } else {
                    ++r; // 版本一致窗内的完整读
                }
            }
        }
    } while (test_time_condition(test));

    st->writes[self_cpu] += w;
    st->reads[self_cpu] += r;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int as5_finish(struct test *test)
{
    auto *st = static_cast<As5State *>(test->data);

    uint64_t tw = 0, tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tw += st->writes[c];
        tr += st->reads[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("atomic_simd_512_shared: %llu bad rounds survived to "
                        "cleanup (global writes=%llu reads=%llu)",
                        (unsigned long long)tb, (unsigned long long)tw,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tw == 0 && tr == 0) {
        report_fail_msg("atomic_simd_512_shared: no write or read rounds at "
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

DECLARE_TEST(atomic_simd_512_shared,
             "Shared 512b channel tear detection (REAL replacement for the "
             "nominal atomic_simd_512, whose per-thread private channel made "
             "cross-core tearing structurally impossible): ALL workers share "
             "ONE 64B channel written full-width via 4x vst1q under a CAS "
             "writer lock with in-lock seqlock (even-only +2 publish — the "
             "plan's bare fetch_add claim would replay the original odd/even "
             "stomp), per-epoch framework-RNG random 64B payload dual-copied "
             "to an aligned mirror line, lock-free three-state readers "
             "compare the two paths bit-wise and report epoch/first-lane/"
             "both-raws (ARM64)")
    .test_init = as5_init,
    .test_run = as5_run,
    .test_cleanup = as5_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
