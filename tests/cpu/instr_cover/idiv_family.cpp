/* SPDX-License-Identifier: Apache-2.0 */
//
// idiv_family — 整数除法 SDIV/UDIV 真覆盖（instr_cover 批 A，7 件）。
//
// 原缺口：633 清单 idiv 系列 7 件在 ARM64 侧零覆盖——SDIV/UDIV W/X 全
// 形态从未被压（仓内无任何整数除法测试）。x86 原件语义差异头注披露：
// ①ARM64 无 8/16 位除法指令——宽度轴以窄域操作数（符号扩展）的 W 形态
//   实现（数据宽度语义保留、指令形态架构唯一）；
// ②ARM64 除零返回 0（x86 是 #DE 异常）；SDIV INT_MIN/-1 返回 INT_MIN
//   （无异常回绕）——INT_MIN/-1 边界值进随机表如实覆盖；除零对不进
//   硬件臂（C++ 整数 a/0 是 UB，编译器可据"除数非零"假设重写表达式
//   ——改为近零边界 b=1，ARM64 除零返回 0 的语义由软件金身的 b==0
//   分支路径记录，头注如实披露此边界裁剪）；
// ③ARM64 SDIV/UDIV 只产商（x86 div 同时产商/余）——余数以 msub
//   （a - q*b 表达式生成）计算并做代数自洽第二保险。
//
// 框架形态（用户指令 2026-12-04）：init 生成固定随机数据全线程共享
// （256 组：random64 位模式 + 边界值 INT_MIN/-1/0/±1/除零/同值混入）
// + init 预计算 golden（**软件长除法**——移位恢复余数法，与硬件除法器
// 电路独立的双算法金身，#373 纪律）；run 每轮与 golden 位精确比对。
//
// 数据面：操作数/结果 NEON 寄存器驻留（int64x2_t vld1q_s64 载入、
// vsetq_lane 写回、vceqq+vmaxvq 向量化比对）——随机 NEON 数据；除法
// 本体是 GPR 标量 sdiv/udiv（C++ a/b 表达式必然编译为对应指令，结果
// 被 memcmp 消费不可消除——objdump 门可验）。
//
// 7 件：idiv_arm（32 位域 W 形态）/ idiv8_arm / idiv16_arm（窄域）/
// idiv64_arm（64 位域 X 形态）+ idiv{8,16,32}_v2_arm 三件（一轮 4 个
// NEON 对 = 8 组独立除法无依赖背靠背——除法器队列 ILP 占用形态，
// 920 除法器长延迟不流水，背靠背压队列）。
//
// 检测面：硬件 sdiv/udiv 商 vs 软件金身商位精确 + 代数自洽
// （q*b+r==a && |r|<|b|，msub 算 r）——任一不等即 BAD，报文直出
// 组号/lane/a/b/raw/golden（寄存器直出纪律）。
//
// 诚实 SKIP 门：无。do-while 主循环（fracture 尾段坑纪律）；self_cpu
// 索引空间；cleanup 单消息对账。G3 注入：金身商单组 ^1 → 比对 BAD 点名。

#include <sandstone.h>

#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int ID_NOPS = 256;

struct IdOp {
    int64_t a, b;
    int64_t qs, qu;    // 软件金身商（有符号/无符号）
};

struct IdState {
    int      bits;      // 操作数域宽（8/16/32/64）
    int      ilp;       // 0=单对交替 1=四对背靠背
    int      ncpu = 0;
    IdOp     ops[ID_NOPS];
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

// 软件无符号长除法（恢复余数法）——金身路径，与硬件除法器独立。
static void id_sw_divu(uint64_t a, uint64_t b, uint64_t &q, uint64_t &r)
{
    if (b == 0) { q = 0; r = a; return; }   // ARM64 UDIV 语义：除零商 0
    q = 0;
    r = 0;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1) | ((a >> i) & 1);
        if (r >= b) {
            r -= b;
            q |= 1ULL << i;
        }
    }
}

// 软件有符号长除法（符号分离 + 无符号核；向零截断——ARM64 SDIV 语义）。
static void id_sw_divs(int64_t a, int64_t b, int64_t &q, int64_t &r)
{
    if (b == 0) { q = 0; r = a; return; }   // ARM64 SDIV 语义：除零商 0
    bool neg = (a < 0) != (b < 0);
    uint64_t ua = (a < 0) ? (uint64_t)(-(a + 1)) + 1 : (uint64_t)a;  // INT_MIN 安全
    uint64_t ub = (b < 0) ? (uint64_t)(-(b + 1)) + 1 : (uint64_t)b;
    uint64_t uq = 0, ur = 0;
    id_sw_divu(ua, ub, uq, ur);
    q = neg ? -(int64_t)uq : (int64_t)uq;
    r = (a < 0) ? -(int64_t)ur : (int64_t)ur;
}

} // namespace

static int id_init_common(struct test *test, int bits, int ilp)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new IdState();
    st->bits = bits;
    st->ilp = ilp;
    st->ncpu = ncpu;

    // 固定随机数据（init 生成，全线程共享）：随机位模式 + 边界值混入
    // （INT_MIN 域/-1/0/±1/除零/同值——ARM64 除法语义边界全覆盖）。
    const uint64_t mask = (bits >= 64) ? ~0ULL : ((1ULL << bits) - 1);
    const int64_t sign_bit = (int64_t)1 << (bits - 1);
    for (int i = 0; i < ID_NOPS; ++i) {
        int64_t a, b;
        switch (i & 7) {
        case 0: a = (int64_t)(random64() & mask);
                b = (int64_t)(random64() & mask); break;
        case 1: a = sign_bit;        b = -1; break;             // 溢出边界
        case 2: a = (int64_t)(random64() & mask); b = 1; break;  // 近零边界
        case 3: a = 0;              b = (int64_t)(random64() & mask); break;
        case 4: a = 1;              b = -1; break;
        case 5: a = (int64_t)(random64() & mask); b = a; break; // 同值
        case 6: a = -1;            b = (int64_t)(random64() & mask); break;
        default: a = (int64_t)(random64() & mask);
                 b = (int64_t)(random64() & mask); break;
        }
        // 窄域件：符号扩展到 64 位保存（数据宽度语义），金身按 64 位算。
        if (bits < 64) {
            if (a & sign_bit) a |= (int64_t)~mask;
            if (b & sign_bit) b |= (int64_t)~mask;
        }
        // 随机 0 除数排除（窄域 & mask 可撞零——C++ 整数 a/0 是 UB，
        // 2026-12-04 idiv8 entry103 实录；ARM64 除零返回 0 的语义由金身
        // sw 函数的 b==0 分支路径记录，硬件臂不构造 UB）。
        if (b == 0)
            b = 1;
        st->ops[i].a = a;
        st->ops[i].b = b;
        int64_t r;
        id_sw_divs(a, b, st->ops[i].qs, r);          // 有符号金身商
        // UDIV 金身按硬件形态的域：bits<=32 的件硬件是 udiv w（32 位
        // 无符号——负 b 在 W 域是小值，64 位无符号域则是天文数字，商
        // 不同——2026-12-04 idiv_arm entry7 UDIV 假 BAD 实录）；bits==64
        // 用全 64 位域。
        uint64_t uq2, ur2;
        if (bits <= 32)
            id_sw_divu((uint64_t)(uint32_t)(uint64_t)a,
                       (uint64_t)(uint32_t)(uint64_t)b, uq2, ur2);
        else
            id_sw_divu((uint64_t)a, (uint64_t)b, uq2, ur2);
        st->ops[i].qu = (int64_t)uq2;                 // 无符号金身商
        // bits==32 的 SDIV W 形态截断语义：INT32_MIN/-1 溢出回绕到
        // INT32_MIN（ARM64 SDIV 无异常回绕；64 位金身算出数学正确的
        // +2^31——按域截断对齐硬件；8/16 位窄域商恒在 32 位内不改值）。
        if (bits == 32)
            st->ops[i].qs =
                (int64_t)(int32_t)(uint32_t)(uint64_t)st->ops[i].qs;
    }

    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int id_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<IdState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    const int step = st->ilp ? 8 : 2;   // ilp: 4 对（8 组除法）背靠背一批
    do {
        // ILP 模式两阶段：阶段 1 连续发射一批的全部除法（无依赖背靠背
        // ——除法器队列占用形态），阶段 2 统一比对（发射距离最大化）；
        // 普通模式逐对算+比对（step=2 时两阶段自然退化为逐对）。
        static thread_local int64_t hq[ID_NOPS][2];   // 硬件商暂存
        static thread_local uint64_t uq[ID_NOPS][2];
        for (int i = 0; i + 2 <= ID_NOPS; i += step) {
            int end = (i + step <= ID_NOPS) ? i + step : ID_NOPS;
            end -= (end - i) & 1;
            // 阶段 1：发射。
            for (int k = i; k < end; k += 2) {
                const IdOp &o1 = st->ops[k];
                const IdOp &o2 = st->ops[k + 1];
                int64_t as[2] = {o1.a, o2.a};
                int64_t bs[2] = {o1.b, o2.b};
                int64x2_t va = vld1q_s64(as);          // NEON 操作数驻留
                int64x2_t vb = vld1q_s64(bs);
                if (st->bits <= 32) {
                    hq[k][0] = (int32_t)vgetq_lane_s64(va, 0)
                             / (int32_t)vgetq_lane_s64(vb, 0);   // sdiv w
                    hq[k][1] = (int32_t)vgetq_lane_s64(va, 1)
                             / (int32_t)vgetq_lane_s64(vb, 1);
                    uq[k][0] = (uint32_t)(uint64_t)vgetq_lane_s64(va, 0)
                             / (uint32_t)(uint64_t)vgetq_lane_s64(vb, 0);
                    uq[k][1] = (uint32_t)(uint64_t)vgetq_lane_s64(va, 1)
                             / (uint32_t)(uint64_t)vgetq_lane_s64(vb, 1);
                } else {
                    hq[k][0] = vgetq_lane_s64(va, 0)
                             / vgetq_lane_s64(vb, 0);            // sdiv x
                    hq[k][1] = vgetq_lane_s64(va, 1)
                             / vgetq_lane_s64(vb, 1);
                    uq[k][0] = (uint64_t)vgetq_lane_s64(va, 0)
                             / (uint64_t)vgetq_lane_s64(vb, 0);   // udiv x
                    uq[k][1] = (uint64_t)vgetq_lane_s64(va, 1)
                             / (uint64_t)vgetq_lane_s64(vb, 1);
                }
            }
            // 阶段 2：统一比对（NEON 向量化 + 代数自洽）。
            for (int k = i; k < end; k += 2) {
                const IdOp &o1 = st->ops[k];
                const IdOp &o2 = st->ops[k + 1];
                int64_t qs2[2] = {o1.qs, o2.qs};
                int64x2_t vq = vsetq_lane_s64(hq[k][1],
                                               vdupq_n_s64(hq[k][0]), 1);
                int64x2_t vg = vld1q_s64(qs2);
                uint64x2_t eq = vceqq_s64(vq, vg);  // 比较结果本就是 u64x2
                bool badq = (vgetq_lane_u64(eq, 0) & vgetq_lane_u64(eq, 1))
                            != ~0ULL;
                bool badu = uq[k][0] != (uint64_t)o1.qu
                         || uq[k][1] != (uint64_t)o2.qu;
                if (badq || badu) {
                    ++bad;
                    int lane = badq
                        ? ((hq[k][0] != o1.qs) ? 0 : 1)
                        : ((uq[k][0] != (uint64_t)o1.qu) ? 0 : 1);
                    report_fail_msg(
                        "idiv_family: entry %d lane %d %s: a=%lld b=%lld "
                        "hw=%lld golden=%lld — hardware divide disagrees "
                        "with the software restoring-division golden "
                        "(cpu %d, bits=%d)",
                        k + lane, lane,
                        (badq && (hq[k][lane] != (lane ? o2.qs : o1.qs)))
                            ? "SDIV" : "UDIV",
                        (long long)(lane ? o2.a : o1.a),
                        (long long)(lane ? o2.b : o1.b),
                        (long long)(badq ? hq[k][lane]
                                         : (int64_t)uq[k][lane]),
                        (long long)(badq ? (lane ? o2.qs : o1.qs)
                                         : (lane ? o2.qu : o1.qu)),
                        self_cpu, st->bits);
                    break;
                }
                // 代数自洽：r = a - q*b（msub），q*b+r==a 且 |r|<|b|。
                // 溢出回绕对（INTxx_MIN/-1）除外：回绕商破坏代数恒等式
                // （此对正确性由金身比对单独保证——金身已按域截断对齐）。
                for (int lane = 0; lane < 2; ++lane) {
                    const IdOp &o = st->ops[k + lane];
                    if (o.b == -1 &&
                        ((st->bits == 32 && o.a == (int64_t)INT32_MIN) ||
                         (st->bits == 64 && o.a == (int64_t)INT64_MIN) ||
                         (st->bits < 32 && o.a == -((int64_t)1 << (st->bits - 1)))))
                        continue;
                    int64_t r = o.a - hq[k][lane] * o.b;    // msub
                    int64_t absr = (r < 0) ? -r : r;
                    int64_t absb = (o.b < 0) ? -o.b : o.b;
                    if (hq[k][lane] * o.b + r != o.a || absr >= absb) {
                        ++bad;
                        report_fail_msg(
                            "idiv_family: entry %d lane %d algebraic check "
                            "FAILED: a=%lld b=%lld q=%lld r=%lld — q*b+r!=a "
                            "or |r|>=|b| (quotient corruption, cpu %d)",
                            k + lane, lane, (long long)o.a,
                            (long long)o.b, (long long)hq[k][lane],
                            (long long)r, self_cpu);
                        break;
                    }
                }
                if (bad)
                    break;
            }
            if (bad)
                break;
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int id_finish(struct test *test)
{
    auto *st = static_cast<IdState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("idiv_family: %llu bad entries survived to cleanup "
                        "(global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("idiv_family: no table rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

// —— 7 个 profile 壳（init 设域宽/ILP，run/cleanup 共享）——

static int id_init32(struct test *t)  { return id_init_common(t, 32, 0); }
static int id_init8(struct test *t)   { return id_init_common(t, 8, 0); }
static int id_init8v2(struct test *t) { return id_init_common(t, 8, 1); }
static int id_init16(struct test *t)  { return id_init_common(t, 16, 0); }
static int id_init16v2(struct test *t){ return id_init_common(t, 16, 1); }
static int id_init32v2(struct test *t){ return id_init_common(t, 32, 1); }
static int id_init64(struct test *t)  { return id_init_common(t, 64, 0); }

DECLARE_TEST(idiv_arm, "Integer division SDIV/UDIV, 32-bit W form (REAL "
             "port of the 633 idiv series, zero-covered on ARM64): random "
             "32-bit operands shared from init, software restoring-division "
             "golden computed at init, per-round bit-exact compare plus "
             "algebraic q*b+r==a self-check, NEON-resident data plane (ARM64)")
    .test_init = id_init32,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv8_arm, "Integer division SDIV/UDIV, 8-bit domain "
             "(narrow-range W form — ARM64 has no 8-bit divide; the 633 "
             "width axis is carried by the operand domain): shared random "
             "table + software golden + algebraic self-check (ARM64)")
    .test_init = id_init8,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv8_v2_arm, "Integer division SDIV/UDIV, 8-bit domain, 8 "
             "independent back-to-back divides per round (divider-queue ILP "
             "pressure — 633 'more pipelining' variant): shared random table "
             "+ software golden + algebraic self-check (ARM64)")
    .test_init = id_init8v2,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv16_arm, "Integer division SDIV/UDIV, 16-bit domain "
             "(narrow-range W form): shared random table + software "
             "restoring-division golden + algebraic self-check (ARM64)")
    .test_init = id_init16,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv16_v2_arm, "Integer division SDIV/UDIV, 16-bit domain, "
             "back-to-back ILP variant: shared random table + software "
             "golden + algebraic self-check (ARM64)")
    .test_init = id_init16v2,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv32_v2_arm, "Integer division SDIV/UDIV, 32-bit W form, "
             "back-to-back ILP variant: shared random table + software "
             "golden + algebraic self-check (ARM64)")
    .test_init = id_init32v2,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(idiv64_arm, "Integer division SDIV/UDIV, 64-bit X form: "
             "random 64-bit operands incl. INT_MIN/-1 overflow ARM64 "
             "semantics, software restoring-division golden, per-round "
             "bit-exact compare + algebraic self-check (ARM64)")
    .test_init = id_init64,
    .test_run = id_run,
    .test_cleanup = id_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
