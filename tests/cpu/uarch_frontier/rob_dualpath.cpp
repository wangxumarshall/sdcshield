/* SPDX-License-Identifier: Apache-2.0 */
//
// rob_ctrlbit_dualpath — ROB 控制位翻转检测（uarch_frontier 1/5）。
//
// 缺口（审计 #10 挂账项）：robfill 类件只压满不检错——ROB（Reorder
// Buffer）项的 resolved/mispredict 控制位翻转会导致指令被错误回滚
// 或提前退休，单一路径形态结构性测不出（结果对就对）。
//
// 本件双形态互检：
//   满压形态：8 条独立长链（每链 128 步 csel/cinc 条件选择 + 链首
//   sdiv 长延迟延迟退休）同时驻留 ROB——链间无依赖让乱序引擎把 ROB
//   填满，条件位由共享随机数据驱动；csel（C++ 三元编译——objdump
//   门验 csel 在位）不走分支，其 resolved 位在 ROB 中标记——控制位
//   错翻改变选择结果。
//   顺序形态：同数据同逻辑，逐链串行短步（ROB 占用最小）。
//   init 标量模型：同语义的纯算术模型（独立第三路径）。
//   断言：满压终态 == 顺序终态 == golden（三方互检——错误只可能出在
//   满压形态，任何一错即点名形态/链号/期望/实际）。
//
// 框架形态（用户指令）：init 固定随机数据全线程共享 + golden 预计算
// + run 每轮比对。do-while；self_cpu；cleanup 单消息。

#include <sandstone.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int RB_CHAINS = 8;
constexpr int RB_STEPS = 128;
constexpr int RB_LANES = 32;    // 每链数据槽数（条件源）

struct RbState {
    uint64_t lane[RB_LANES];    // 随机条件/数据源（全线程共享）
    uint64_t golden[RB_CHAINS];// 标量模型终态
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

// 链步进（三元 → csel；两形态与金身同式）。
static inline uint64_t rb_step(uint64_t s, uint64_t d, int k)
{
    uint64_t cond = (s >> 3) ^ d ^ (uint64_t)k;
    uint64_t a = s + d + (uint64_t)k;
    uint64_t b = s ^ (d << 1);
    // csel 群：四个条件选择嵌套（编译为 4 条 csel/csinc）
    uint64_t r0 = (cond & 1) ? a : b;
    uint64_t r1 = (cond & 2) ? (r0 + 1) : (r0 ^ d);
    uint64_t r2 = (cond & 4) ? (r1 * 3 + 1) : (r1 - d);
    uint64_t r3 = (cond & 8) ? (r2 ^ (r2 >> 7)) : (r2 + (d >> 3));
    return r3;
}

// 标量模型（第三路径：init 期与两形态同式展开——语义等价、路径独立）。
static uint64_t rb_model_chain(const RbState *st, int chain)
{
    uint64_t s = st->lane[chain] ^ 0xA5A5A5A5DEADBEEFULL;
    uint64_t d = st->lane[(chain + 7) & (RB_LANES - 1)];
    // 链首 sdiv 长延迟（两形态都有——形态差异只在链间并行度）。
    s = s / (d | 1);                                  // sdiv（非零除数）
    for (int k = 0; k < RB_STEPS; ++k)
        s = rb_step(s, d, k);
    return s;
}

} // namespace

static int rb_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new RbState();
    for (int i = 0; i < RB_LANES; ++i)
        st->lane[i] = random64();
    for (int c = 0; c < RB_CHAINS; ++c)
        st->golden[c] = rb_model_chain(st, c);

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int rb_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RbState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 满压形态：8 链并行展开（链间无依赖——ROB 塞满 + 链首 sdiv
        // 长延迟让后续链的 csel 长驻 ROB 不退休——控制位驻留窗口最大化）。
        uint64_t full[RB_CHAINS];
        for (int c = 0; c < RB_CHAINS; ++c) {
            uint64_t d = st->lane[(c + 7) & (RB_LANES - 1)];
            full[c] = st->lane[c] ^ 0xA5A5A5A5DEADBEEFULL;
            full[c] = full[c] / (d | 1);              // sdiv 长延迟
        }
        for (int k = 0; k < RB_STEPS; ++k)
            for (int c = 0; c < RB_CHAINS; ++c)       // 链间交替步进
                full[c] = rb_step(full[c],
                                  st->lane[(c + 7) & (RB_LANES - 1)], k);

        // 顺序形态：同数据逐链短步（ROB 占用最小）。
        uint64_t seq[RB_CHAINS];
        for (int c = 0; c < RB_CHAINS; ++c) {
            uint64_t d = st->lane[(c + 7) & (RB_LANES - 1)];
            uint64_t s = st->lane[c] ^ 0xA5A5A5A5DEADBEEFULL;
            s = s / (d | 1);
            for (int k = 0; k < RB_STEPS; ++k)
                s = rb_step(s, d, k);
            seq[c] = s;
        }

        // 三方互检。
        for (int c = 0; c < RB_CHAINS; ++c) {
            if (full[c] != seq[c] || full[c] != st->golden[c]) {
                ++bad;
                report_fail_msg(
                    "rob_ctrlbit_dualpath: chain %d disagreement: "
                    "full-ROB=%llu sequential=%llu model-golden=%llu — "
                    "the max-ROB-pressure form diverged (control-bit "
                    "flip / wrong-retire suspicion; cpu %d)",
                    c, (unsigned long long)full[c],
                    (unsigned long long)seq[c],
                    (unsigned long long)st->golden[c], self_cpu);
                break;
            }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int rb_finish(struct test *test)
{
    auto *st = static_cast<RbState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rob_ctrlbit_dualpath: %llu bad chains survived to "
                        "cleanup (global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rob_ctrlbit_dualpath: no rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rob_ctrlbit_dualpath, "ROB control-bit flip detection via "
             "dual-form cross-check (audit item #10, the last open item: "
             "robfill-style tests only fill without checking): the same "
             "csel-driven random chains run in a max-ROB-pressure form "
             "(8 independent chains + leading long-latency SDIVs keeping "
             "csel resolutions resident) vs a minimal sequential form vs "
             "an init-time scalar model — three-way disagreement localizes "
             "to the full-ROB form (ARM64)")
    .test_init = rb_init,
    .test_run = rb_run,
    .test_cleanup = rb_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
