/* SPDX-License-Identifier: Apache-2.0 */
//
// sb_saturation_burst — store buffer 深度饱和背压真覆盖
// （uarch_frontier 4/5）。
//
// 缺口：waw2str/dstr4 已盖 WAW 序与发射密度；SB（store buffer）深度
// **饱和**时的背压行为（满后 store 停发/合并排水路径变化）无专件。
//
// 本件双臂（N 梯度 {8,16,32,64,128}——920 SB 深度未公开，梯度覆盖）：
//   同址 WAW 臂：N 个不同随机值背靠背 str 同一地址（asm volatile
//   单条 str 每迭代——编译器不可重排），burst 后读回必须 == 最后一值
//   （SB 排水的 WAW 序保持——同址后写胜出架构保证，违反即 SDC）；
//   异址落地臂：N 个 store 各写不同地址（各自值），burst 后逐地址
//   读回全对（SB 满后丢 store / 排水错址检测）。
//   asm 形态：每 store 一条 asm volatile str（vst1q 会被编译器调度，
//   asm 钉死背靠背发射序——G2 objdump 门验 str 密度在位）。
//
// 框架形态（用户指令）：init 固定随机数据全线程共享 + golden 预计算
// + run 每轮比对。do-while；self_cpu；cleanup 单消息。

#include <sandstone.h>

#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int SB_GRAD = 5;
constexpr int SB_N[SB_GRAD] = {8, 16, 32, 64, 128};
constexpr int SB_MAXN = 128;
constexpr int SB_ROWS = 2;           // 同址行 + 异址区共用一块

struct SbState {
    // per-worker 目的区（全核多 worker 并发写消除——全核门实录）。
    alignas(64) uint8_t *area = nullptr;  // ncpu × (SB_MAXN+8) × 16
    alignas(64) uint8_t *same = nullptr;  // ncpu × 16
    uint64_t vals[SB_MAXN];            // 每轮随机值表（burst 源，只读）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int sb_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new SbState();
    for (int i = 0; i < SB_MAXN; ++i)
        st->vals[i] = random64();
    st->area = static_cast<uint8_t *>(
        calloc((size_t)ncpu * (SB_MAXN + 8), 16));
    st->same = static_cast<uint8_t *>(calloc((size_t)ncpu, 16));
    if (!st->area || !st->same) {
        free(st->area); free(st->same); delete st;
        return -ENOMEM;
    }

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int sb_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<SbState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int g = 0; g < SB_GRAD && !bad; ++g) {
            int n = SB_N[g];
            // —— 同址 WAW 臂：N 个不同值背靠背 asm str 同址 ——
            // asm 习语（批次 10 教训）："w" 约束的 v 寄存器不由模板
            // 内的 q0 承载——值搬运全在 asm 内（ldr q0 + str q0）。
            uint8_t *same = st->same + (size_t)self_cpu * 16;
            for (int i = 0; i < n; ++i) {
                __asm__ volatile(
                    "ldr q0, [%[src]]\n\t"
                    "str q0, [%[p]]"
                    :
                    : [src] "r" (&st->vals[i]), [p] "r" (same)
                    : "v0", "memory");
            }
            // 读回 == 最后一值。
            uint64_t got, want = st->vals[n - 1];
            memcpy(&got, same, 8);
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "sb_saturation_burst: same-address WAW burst N=%d "
                    "final value %llu, want %llu — store-buffer drain "
                    "violated last-write-wins (cpu %d)",
                    n, (unsigned long long)got,
                    (unsigned long long)want, self_cpu);
                break;
            }

            // —— 异址落地臂：N 个 store 各写不同地址（per-worker 区）。
            uint8_t *area = st->area + (size_t)self_cpu * (SB_MAXN + 8) * 16;
            for (int i = 0; i < n; ++i) {
                __asm__ volatile(
                    "ldr q0, [%[src]]\n\t"
                    "str q0, [%[p]]"
                    :
                    : [src] "r" (&st->vals[i]), [p] "r" (area + (size_t)i * 16)
                    : "v0", "memory");
            }
            // 逐地址读回。
            for (int i = 0; i < n; ++i) {
                uint64_t got, want = st->vals[i];
                memcpy(&got, area + (size_t)i * 16, 8);
                if (got != want) {
                    ++bad;
                    report_fail_msg(
                        "sb_saturation_burst: distinct-address burst N=%d "
                        "slot %d landed %llu, want %llu — store lost or "
                        "misdirected at saturation (cpu %d)",
                        n, i, (unsigned long long)got,
                        (unsigned long long)want, self_cpu);
                    break;
                }
            }
            if (bad)
                break;
            // 收尾：异址区重污染（下轮污染检测继续有效）。
            for (int i = 0; i < SB_MAXN + 8; ++i)
                memset(area + (size_t)i * 16, 0x5A, 16);
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int sb_finish(struct test *test)
{
    auto *st = static_cast<SbState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("sb_saturation_burst: %llu bad bursts survived to "
                        "cleanup (global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("sb_saturation_burst: no rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    free(st->area);
    free(st->same);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(sb_saturation_burst, "Store-buffer depth saturation backpressure "
             "(beyond waw2str/dstr4 which cover ordering and density): "
             "back-to-back asm-pinned stores at N gradient {8,16,32,64,128} "
             "— same-address WAW arm (final value must win after drain) "
             "plus distinct-address arm (every store must land its slot at "
             "saturation) with random payloads (ARM64)")
    .test_init = sb_init,
    .test_run = sb_run,
    .test_cleanup = sb_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
