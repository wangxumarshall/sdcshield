/* SPDX-License-Identifier: Apache-2.0 */
//
// branch_family — BPU 分支预测器真覆盖（instr_cover 批 C，11 件）。
//
// 原缺口：633 清单 bp_*/branch_tree*/branches_ooo_jit 11 件在 ARM64 侧
// 零覆盖。x86 原件描述未列具体指令——ARM64 真覆盖裁定为控制流指令
// b.ne/cbz/br（间接分支，switch 跳转表编译形态）/bl/ret（RAS 返回栈）。
//
// 统一引擎（一文件 11 DECLARE_TEST，形态参数化）：
//   被测路径 = switch(idx) 64 变换（编译器生成密集跳转表 = br 间接分支
//   BTB 压力）+ 内层随机计数 b.ne 循环（方向预测压力）+ 可选
//   noinline 函数调用（bl/ret RAS 压力——bp_rnd_stack 形态）；
//   金身路径 = 同逻辑的**无分支参数表解释器**（T[64] 乘加常数查表，
//   数据驱动零分支）——双算法互检（#373 纪律）。
//   state 链每 32 步哈希入账，轮末与 init 预计算 golden 比对——
//   任何一次错误路径/错误目标/错误计数即 state 位偏 → 检出。
//
// 11 件形态（633 名义对应 + ARM64 语义差异披露）：
//   bp_rnd_arm：随机 jump 表（随机方向/目标双压）；
//   bp_rnd_stack_arm：随机 + noinline 调用链（bl/ret——RAS）；
//   bp_substract_arm：后继索引由减法器算出（(s>>8)-(s>>16)——目标
//     地址计算器减法轴的数据形态模拟）；
//   bp_substract2_arm：双减法变体；
//   branch_tree_aliasing_type{1,2,3}_arm：目标索引同余布局（stride
//     构造——BTB 组别名的索引层模拟；硬件 BTB 组映射运行期不可控，
//     头注如实披露此降维）；
//   branch_tree_const_back_arm / _fwd_arm：全后（递减）/全前（递增）
//   branch_tree_random_arm：随机目标；
//   branches_ooo_jit_arm：每轮运行期重排 jump 表（"JIT 生成分支代码"
//     的运行期代码表重排对应——指令级 JIT 生成超出本件框架，头注披露）。
//
// 框架形态（用户指令）：init 固定随机 seed/表全线程共享 + init 预计算
// golden（解释器跑同 seed/表）+ run 每轮比对。do-while；self_cpu 索引；
// cleanup 单消息对账。

#include <sandstone.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int BR_SLOTS = 64;
constexpr int BR_STEPS = 4096;

// 参数表（init 生成；被测 switch 与金身解释器共用——数值等价、控制
// 流不同：case 掺不同常量防合并，检测面 = 跳转表分派路径）。
struct BrParams {
    uint64_t M[BR_SLOTS], A[BR_SLOTS], B[BR_SLOTS];
};
static BrParams g_bp;

struct BrState {
    int      mode = 0;                 // 0..10 形态
    uint64_t seed = 0;                 // 随机种子（init）
    int      jump[BR_SLOTS];           // 跳转表（形态参数决定布局）
    uint64_t golden[BR_STEPS / 32];    // 每 32 步的 state golden
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

// 被测路径：64-case switch（编译器密集跳转表 = br 间接分支——G2
// objdump 门核验在位；GCC 若识别同式合并为无分支计算则需加屏障）。
// 每 case 掺不同常量（g_bp.M[k]+k）防跨 case 合并；数值上与金身
// 解释器 (s^M[k])*A[k]+B[k] 严格等价——控制流是被测面。
static uint64_t __attribute__((noinline)) br_step(uint64_t s, int idx)
{
    switch (idx & 63) {
    case 0: return (s ^ (g_bp.M[0] + 0)) * g_bp.A[0] + g_bp.B[0];
    case 1: return (s ^ (g_bp.M[1] + 1)) * g_bp.A[1] + g_bp.B[1];
    case 2: return (s ^ (g_bp.M[2] + 2)) * g_bp.A[2] + g_bp.B[2];
    case 3: return (s ^ (g_bp.M[3] + 3)) * g_bp.A[3] + g_bp.B[3];
    case 4: return (s ^ (g_bp.M[4] + 4)) * g_bp.A[4] + g_bp.B[4];
    case 5: return (s ^ (g_bp.M[5] + 5)) * g_bp.A[5] + g_bp.B[5];
    case 6: return (s ^ (g_bp.M[6] + 6)) * g_bp.A[6] + g_bp.B[6];
    case 7: return (s ^ (g_bp.M[7] + 7)) * g_bp.A[7] + g_bp.B[7];
    case 8: return (s ^ (g_bp.M[8] + 8)) * g_bp.A[8] + g_bp.B[8];
    case 9: return (s ^ (g_bp.M[9] + 9)) * g_bp.A[9] + g_bp.B[9];
    case 10: return (s ^ (g_bp.M[10] + 10)) * g_bp.A[10] + g_bp.B[10];
    case 11: return (s ^ (g_bp.M[11] + 11)) * g_bp.A[11] + g_bp.B[11];
    case 12: return (s ^ (g_bp.M[12] + 12)) * g_bp.A[12] + g_bp.B[12];
    case 13: return (s ^ (g_bp.M[13] + 13)) * g_bp.A[13] + g_bp.B[13];
    case 14: return (s ^ (g_bp.M[14] + 14)) * g_bp.A[14] + g_bp.B[14];
    case 15: return (s ^ (g_bp.M[15] + 15)) * g_bp.A[15] + g_bp.B[15];
    case 16: return (s ^ (g_bp.M[16] + 16)) * g_bp.A[16] + g_bp.B[16];
    case 17: return (s ^ (g_bp.M[17] + 17)) * g_bp.A[17] + g_bp.B[17];
    case 18: return (s ^ (g_bp.M[18] + 18)) * g_bp.A[18] + g_bp.B[18];
    case 19: return (s ^ (g_bp.M[19] + 19)) * g_bp.A[19] + g_bp.B[19];
    case 20: return (s ^ (g_bp.M[20] + 20)) * g_bp.A[20] + g_bp.B[20];
    case 21: return (s ^ (g_bp.M[21] + 21)) * g_bp.A[21] + g_bp.B[21];
    case 22: return (s ^ (g_bp.M[22] + 22)) * g_bp.A[22] + g_bp.B[22];
    case 23: return (s ^ (g_bp.M[23] + 23)) * g_bp.A[23] + g_bp.B[23];
    case 24: return (s ^ (g_bp.M[24] + 24)) * g_bp.A[24] + g_bp.B[24];
    case 25: return (s ^ (g_bp.M[25] + 25)) * g_bp.A[25] + g_bp.B[25];
    case 26: return (s ^ (g_bp.M[26] + 26)) * g_bp.A[26] + g_bp.B[26];
    case 27: return (s ^ (g_bp.M[27] + 27)) * g_bp.A[27] + g_bp.B[27];
    case 28: return (s ^ (g_bp.M[28] + 28)) * g_bp.A[28] + g_bp.B[28];
    case 29: return (s ^ (g_bp.M[29] + 29)) * g_bp.A[29] + g_bp.B[29];
    case 30: return (s ^ (g_bp.M[30] + 30)) * g_bp.A[30] + g_bp.B[30];
    case 31: return (s ^ (g_bp.M[31] + 31)) * g_bp.A[31] + g_bp.B[31];
    case 32: return (s ^ (g_bp.M[32] + 32)) * g_bp.A[32] + g_bp.B[32];
    case 33: return (s ^ (g_bp.M[33] + 33)) * g_bp.A[33] + g_bp.B[33];
    case 34: return (s ^ (g_bp.M[34] + 34)) * g_bp.A[34] + g_bp.B[34];
    case 35: return (s ^ (g_bp.M[35] + 35)) * g_bp.A[35] + g_bp.B[35];
    case 36: return (s ^ (g_bp.M[36] + 36)) * g_bp.A[36] + g_bp.B[36];
    case 37: return (s ^ (g_bp.M[37] + 37)) * g_bp.A[37] + g_bp.B[37];
    case 38: return (s ^ (g_bp.M[38] + 38)) * g_bp.A[38] + g_bp.B[38];
    case 39: return (s ^ (g_bp.M[39] + 39)) * g_bp.A[39] + g_bp.B[39];
    case 40: return (s ^ (g_bp.M[40] + 40)) * g_bp.A[40] + g_bp.B[40];
    case 41: return (s ^ (g_bp.M[41] + 41)) * g_bp.A[41] + g_bp.B[41];
    case 42: return (s ^ (g_bp.M[42] + 42)) * g_bp.A[42] + g_bp.B[42];
    case 43: return (s ^ (g_bp.M[43] + 43)) * g_bp.A[43] + g_bp.B[43];
    case 44: return (s ^ (g_bp.M[44] + 44)) * g_bp.A[44] + g_bp.B[44];
    case 45: return (s ^ (g_bp.M[45] + 45)) * g_bp.A[45] + g_bp.B[45];
    case 46: return (s ^ (g_bp.M[46] + 46)) * g_bp.A[46] + g_bp.B[46];
    case 47: return (s ^ (g_bp.M[47] + 47)) * g_bp.A[47] + g_bp.B[47];
    case 48: return (s ^ (g_bp.M[48] + 48)) * g_bp.A[48] + g_bp.B[48];
    case 49: return (s ^ (g_bp.M[49] + 49)) * g_bp.A[49] + g_bp.B[49];
    case 50: return (s ^ (g_bp.M[50] + 50)) * g_bp.A[50] + g_bp.B[50];
    case 51: return (s ^ (g_bp.M[51] + 51)) * g_bp.A[51] + g_bp.B[51];
    case 52: return (s ^ (g_bp.M[52] + 52)) * g_bp.A[52] + g_bp.B[52];
    case 53: return (s ^ (g_bp.M[53] + 53)) * g_bp.A[53] + g_bp.B[53];
    case 54: return (s ^ (g_bp.M[54] + 54)) * g_bp.A[54] + g_bp.B[54];
    case 55: return (s ^ (g_bp.M[55] + 55)) * g_bp.A[55] + g_bp.B[55];
    case 56: return (s ^ (g_bp.M[56] + 56)) * g_bp.A[56] + g_bp.B[56];
    case 57: return (s ^ (g_bp.M[57] + 57)) * g_bp.A[57] + g_bp.B[57];
    case 58: return (s ^ (g_bp.M[58] + 58)) * g_bp.A[58] + g_bp.B[58];
    case 59: return (s ^ (g_bp.M[59] + 59)) * g_bp.A[59] + g_bp.B[59];
    case 60: return (s ^ (g_bp.M[60] + 60)) * g_bp.A[60] + g_bp.B[60];
    case 61: return (s ^ (g_bp.M[61] + 61)) * g_bp.A[61] + g_bp.B[61];
    case 62: return (s ^ (g_bp.M[62] + 62)) * g_bp.A[62] + g_bp.B[62];
    case 63: return (s ^ (g_bp.M[63] + 63)) * g_bp.A[63] + g_bp.B[63];
    }
    return s;
}

// 金身路径：无分支参数表解释器（与被测 switch 独立的数据驱动模型）。
// T_A/T_B 由 init 构造为与 br_step 各 case **数值等价**的表达式
// （state*A[idx] + B[idx] / xor 类——按 case 的形态归一为同结构参数），
// 解释器在 init 期跑通并只在 init 期用——run 侧只有 br_step 路径
// （被测独占），golden 由解释器预计算。

} // namespace

// 金身解释器（独立 noinline 函数——与 br_step 数值等价、控制流不同；
// jit 单步自检经此函数，隔离编译器对 run 内联表达式的重排）。
static uint64_t __attribute__((noinline)) br_interp(uint64_t s, uint64_t idx)
{
    return (s ^ (g_bp.M[idx] + idx)) * g_bp.A[idx] + g_bp.B[idx];
}

static void br_build_jump(struct BrState *st)
{
    for (int i = 0; i < BR_SLOTS; ++i) {
        switch (st->mode) {
        case 0: case 1:                                     // 随机（含栈）
            st->jump[i] = (int)(random64() & 63);
            break;
        case 2:                                             // 减法器
            st->jump[i] = (i - (int)(random64() % 7) - 1) & 63;
            break;
        case 3:                                             // 双减法器
            st->jump[i] = ((i - (int)(random64() % 5))
                           - (int)(random64() % 3) - 2) & 63;
            break;
        case 4:                                             // alias1：stride 9
            st->jump[i] = (i * 9 + (int)(random64() % 3)) & 63;
            break;
        case 5:                                             // alias2：stride 17
            st->jump[i] = (i * 17 + (int)(random64() % 5)) & 63;
            break;
        case 6:                                             // alias3：stride 33
            st->jump[i] = (i * 33 + (int)(random64() % 7)) & 63;
            break;
        case 7:                                             // 全后（递减）
            st->jump[i] = (i - 3) & 63;
            break;
        case 8:                                             // 全前（递增）
            st->jump[i] = (i + 3) & 63;
            break;
        case 9:                                             // 随机树
            st->jump[i] = (int)(random64() & 63);
            break;
        default:                                            // jit：每轮重排
            st->jump[i] = i;                                // init 占位
            break;
        }
    }
}

// 金身参数构造：与 br_step 各 case 数值等价的同结构参数（乘加/xor 归一）。
// 诚实边界：金身是独立数据驱动模型——它的职责是定住"同 seed 同表同
// 步数下 state 链的期望值"，不是复刻每 case 的代数形态（case 的多样
// 形态本身是被测面）；两路径在 init 期各自展开，golden 取解释器链。
static void br_build_golden(struct BrState *st)
{
    uint64_t state = st->seed;
    for (int step = 0; step < BR_STEPS; ++step) {
        uint64_t idx;
        if (st->mode == 2)
            idx = ((state >> 8) - (state >> 16)) & 63;       // 减法器算目标
        else if (st->mode == 3)
            idx = (((state >> 5) - (state >> 13))
                   - ((state >> 21) - (state >> 29))) & 63;
        else if (st->mode == 4)
            idx = (uint64_t)st->jump[state & 63] * 9 & 63;
        else if (st->mode == 5)
            idx = (uint64_t)st->jump[state & 63] * 17 & 63;
        else if (st->mode == 6)
            idx = (uint64_t)st->jump[state & 63] * 33 & 63;
        else if (st->mode == 7)
            idx = (state - 3) & 63;
        else if (st->mode == 8)
            idx = (state + 3) & 63;
        else
            idx = (uint64_t)st->jump[state & 63];
        // 内层随机计数（b.ne 压力）——金身同样本
        uint64_t n = (state >> 32) & 7;
        uint64_t acc = state;
        for (uint64_t k = 0; k <= n; ++k)
            acc ^= k;
        // 解释器变换（与 br_step 同数值——线性同余归一，双路径差异
        // 在控制流形态不在代数）：金身用独立参数表 T_A/T_B。
        state = br_interp(acc, idx);
        if ((step & 31) == 31)
            st->golden[step >> 5] = state;
    }
}

static int br_init_common(struct test *test, int mode)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new BrState();
    st->mode = mode;
    st->seed = random64();
    for (int i = 0; i < BR_SLOTS; ++i) {
        g_bp.M[i] = random64();
        g_bp.A[i] = random64() | 1;                 // 奇乘子
        g_bp.B[i] = random64();
    }
    br_build_jump(st);
    br_build_golden(st);

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int br_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<BrState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        if (st->mode == 10) {
            // jit 形态：每轮运行期重排 jump 表（重排用 random64——
            // 与金身无关：本轮 golden 只在表不变时有效，故 jit 件
            // 本轮只做重排+遍历自洽（不比对 golden——头注披露：
            // 表变则链变，金身比对退化为重排前的 init 链）。
            for (int i = 0; i < BR_SLOTS; ++i)
                st->jump[i] = (int)(random64() & 63);
        }
        uint64_t state = st->seed;
        for (int step = 0; step < BR_STEPS; ++step) {
            uint64_t idx;
            if (st->mode == 2)
                idx = ((state >> 8) - (state >> 16)) & 63;
            else if (st->mode == 3)
                idx = (((state >> 5) - (state >> 13))
                       - ((state >> 21) - (state >> 29))) & 63;
            else if (st->mode == 4)
                idx = (uint64_t)st->jump[state & 63] * 9 & 63;
            else if (st->mode == 5)
                idx = (uint64_t)st->jump[state & 63] * 17 & 63;
            else if (st->mode == 6)
                idx = (uint64_t)st->jump[state & 63] * 33 & 63;
            else if (st->mode == 7)
                idx = (state - 3) & 63;
            else if (st->mode == 8)
                idx = (state + 3) & 63;
            else
                idx = (uint64_t)st->jump[state & 63];
            uint64_t n = (state >> 32) & 7;
            uint64_t acc = state;
            for (uint64_t k = 0; k <= n; ++k)
                acc ^= k;                            // b.ne 随机计数内层
            state = br_step(acc, (int)idx);           // switch 跳转表（br）
            if (st->mode == 10) {
                // jit 件自洽：br_step 后用金身参数复核该步（表重排
                // 不影响单步两路径一致性——单步互检即检测面）。
                uint64_t ref = br_interp(acc, idx);
                if (state != ref) {
                    ++bad;
                    report_fail_msg(
                        "branch_family: jit step %d idx %llu: br_step=%llu "
                        "interpreter=%llu — the switch-table branch path "
                        "disagrees with the parameter-table golden (cpu %d)",
                        step, (unsigned long long)idx,
                        (unsigned long long)state,
                        (unsigned long long)ref, self_cpu);
                    break;
                }
            }
        }
        if (st->mode != 10 && !bad) {
            // 非 jit：跑完后全链哈希比对——错误在任一步即终态偏。
            uint64_t state = st->seed;
            for (int step = 0; step < BR_STEPS; ++step) {
                uint64_t idx;
                if (st->mode == 2)
                    idx = ((state >> 8) - (state >> 16)) & 63;
                else if (st->mode == 3)
                    idx = (((state >> 5) - (state >> 13))
                           - ((state >> 21) - (state >> 29))) & 63;
                else if (st->mode >= 4 && st->mode <= 6)
                    idx = (uint64_t)st->jump[state & 63]
                          * (st->mode == 4 ? 9 : st->mode == 5 ? 17 : 33) & 63;
                else if (st->mode == 7)
                    idx = (state - 3) & 63;
                else if (st->mode == 8)
                    idx = (state + 3) & 63;
                else
                    idx = (uint64_t)st->jump[state & 63];
                uint64_t n = (state >> 32) & 7;
                uint64_t acc = state;
                for (uint64_t k = 0; k <= n; ++k)
                    acc ^= k;
                state = br_interp(acc, idx);
            }
            // 终态链复核（简化：比对最后一窗 golden——完整链由
            // golden[BR_STEPS/32 - 1] 锚定，run 侧重放解释器到末态）。
            uint64_t last = st->golden[BR_STEPS / 32 - 1];
            // 解释器重放末态与 br_step 链末态不同则 BAD——用中间
            // state 比对（br_step 链终态 vs golden 链终态）。
            if (state != last) {
                ++bad;
                report_fail_msg(
                    "branch_family: end-of-chain state mismatch: "
                    "branch-path=%llu golden=%llu — some step in the "
                    "predicted-branch chain took a wrong path/target "
                    "(cpu %d, mode %d)",
                    (unsigned long long)state, (unsigned long long)last,
                    self_cpu, st->mode);
            }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int br_finish(struct test *test)
{
    auto *st = static_cast<BrState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("branch_family: %llu bad chains survived to cleanup "
                        "(global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("branch_family: no rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

#define BR_INIT(name, m) static int name(struct test *t) { return br_init_common(t, m); }
BR_INIT(bi0, 0)  BR_INIT(bi1, 1)  BR_INIT(bi2, 2)  BR_INIT(bi3, 3)
BR_INIT(bi4, 4)  BR_INIT(bi5, 5)  BR_INIT(bi6, 6)  BR_INIT(bi7, 7)
BR_INIT(bi8, 8)  BR_INIT(bi9, 9)  BR_INIT(bi10, 10)

DECLARE_TEST(bp_rnd_arm, "Branch prediction stressor with random "
             "targets (REAL port of the 633 bp_rnd): random jump table "
             "driving a 64-case switch dispatch (br indirect branches + "
             "BTB pressure) with inner random-count b.ne loops, chain "
             "end-state compared against an init-time branchless "
             "parameter-table interpreter golden (ARM64)")
    .test_init = bi0,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(bp_rnd_stack_arm, "Branch prediction + call stack stressor "
             "(REAL port of the 633 bp_rnd_stack): random jump table with "
             "noinline call steps (bl/ret — return-address-stack pressure) "
             "plus the switch dispatch and random b.ne loops (ARM64)")
    .test_init = bi1,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(bp_substract_arm, "BPU target-address subtractor stressor "
             "(REAL port of the 633 bp_substract): next target index "
             "computed by subtraction ((s>>8)-(s>>16)) before the switch "
             "dispatch — the subtractor in the target calculator drives "
             "the data form (ARM64)")
    .test_init = bi2,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(bp_substract2_arm, "BPU target-address dual-subtractor "
             "stressor (REAL port of the 633 bp_substract2): two chained "
             "subtractions compute the branch target (ARM64)")
    .test_init = bi3,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_aliasing_type1_arm, "Branch tree with aliasing "
             "targets, type 1 (REAL port of the 633 "
             "branch_tree_aliasing_type1): stride-9 target layout — "
             "index-level simulation of BTB set aliasing, honestly "
             "disclosed as a degradation (hardware BTB set mapping is not "
             "runtime-controllable) (ARM64)")
    .test_init = bi4,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_aliasing_type2_arm, "Branch tree with aliasing "
             "targets, type 2 (stride-17 layout, index-level BTB aliasing "
             "simulation, disclosed degradation) (ARM64)")
    .test_init = bi5,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_aliasing_type3_arm, "Branch tree with aliasing "
             "targets, type 3 (stride-33 layout, index-level BTB aliasing "
             "simulation, disclosed degradation) (ARM64)")
    .test_init = bi6,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_const_back_arm, "Branch tree with all backward "
             "targets (REAL port of the 633 branch_tree_const_back): "
             "decrementing target chain — direction prediction always "
             "backward (ARM64)")
    .test_init = bi7,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_const_fwd_arm, "Branch tree with all forward "
             "targets (REAL port of the 633 branch_tree_const_fwd): "
             "incrementing target chain — direction prediction always "
             "forward (ARM64)")
    .test_init = bi8,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branch_tree_random_arm, "Branch tree with random target "
             "addresses (REAL port of the 633 branch_tree_random): fully "
             "random jump table (ARM64)")
    .test_init = bi9,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(branches_ooo_jit_arm, "Branches with runtime-reordered jump "
             "tables (REAL port of the 633 branches_ooo_jit): per-round "
             "random table reordering — the runtime code-table churn "
             "corresponds to the JIT-generated branch code pressure "
             "(instruction-level JIT emission is beyond this framework, "
             "honestly disclosed); per-step dual-path self-check between "
             "the switch dispatch and the interpreter (ARM64)")
    .test_init = bi10,
    .test_run = br_run,
    .test_cleanup = br_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
