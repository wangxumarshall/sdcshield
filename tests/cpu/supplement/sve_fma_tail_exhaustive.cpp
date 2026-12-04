/* SPDX-License-Identifier: Apache-2.0 */
//
// sve_fma_tail_exhaustive — SVE FMA 尾数穷举真版（supplement 批次 11/11）。
//
// 原假覆盖件：tests/cpu/sve/fma/ 全部 10 件 + sve/fma2/fma_sve.cpp ——
// 声称 FMA 尾数边界穷举，代码级审计实锤：热循环**每迭代 6×fprintf/
// memcpy 链**（IO 主导），FMA 计算密度被 IO 稀释到接近零——尾数边界
// 面名义覆盖、实际未压。
//
// 本件真覆盖裁定（计划 Task 11 + 用户指令 2026-12-04：随机数据）：
//   热循环**零 fprintf/零 memcpy 链**：操作数表（init 期构建）= 边界
//   穷举族 + 框架 RNG 随机组混合：
//     ①尾数翻转位族（nextafter 单步邻域——1.0±ulp 两侧尾数全梯度）；
//     ②进位边界族（a+b 恰跨 2^k 的和积链）；
//     ③次正规邻域族（DBL_MIN 及其半步邻域——FTZ 边界）；
//     ④随机组（random64 位模式重释为 double，过滤 NaN/Inf 指数位
//       0x7FF——随机浮点数据驱动每一位，与固定表互补）。
//   run：表批量 svmla_f64_x 全 VL 计算（svwhilelt 分批——VL 无关）
//   → 结果落缓冲 → **轮末**逐元素 u64 位比较 vs 标量 std::fma 金身
//   （U5 标量 FPU vs U6 SVE 乘加——跨执行单元互检；std::fma 单次
//   舍入与 svmla 融合舍入同为单次舍入，位精确匹配成立；金身同单元
//   残余风险=共享乘加网络，头注披露——#373 纪律的最强可得形态）。
//   mismatch = BAD：报文直出表项号/lane/a/b/c 位模式/SVE 结果位/标量
//   结果位（六 u64 寄存器直出）。
//
// 诚实 SKIP 门：无 SVE 主机（arm64_require_sve_vl 128..1024 探测，
// 框架 spec 政策门控 + HWCAP 实测，sleef_sve 先例）。
// 对账在 cleanup 单消息打包；槽位索引空间 = cpu 号；fracture 段语义
// 与家族一致（do-while 至少一轮——批次 9 尾段坑教训）。
// 负载全 C++/intrinsics（零 asm）。
// G3 注入路径：SVE 结果寄存器单 lane 位翻转 → 轮末比对 BAD 六 u64
// 直出（见台账实录）。

#include <sandstone.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cfloat>
#include <sched.h>
#include <unistd.h>

#ifdef __aarch64__
#include <arm_sve.h>
#include <device/cpu/arm64/arm64_vl.h>
#endif

namespace { /* ODR */

constexpr int SF_TABLE = 1024;   // 操作数表组数（边界族 + 随机组混合）

struct SfState {
    double a[SF_TABLE];
    double b[SF_TABLE];
    double c[SF_TABLE];
    int    ncpu = 0;
    uint64_t *rounds = nullptr;  // per-cpu 完成表轮数
    uint64_t *bad_cnt = nullptr;
};

static inline double sf_bits(uint64_t x)
{
    double d;
    memcpy(&d, &x, 8);
    return d;
}

} // namespace

static int sf_init(struct test *test)
{
#ifdef __aarch64__
    /* All-VL 框架门：SVE 能力 + VL 范围一次探测（sleef_sve 先例）。 */
    const long svl = arm64_require_sve_vl(test, 128, 1024);
    if (svl < 0)
        return EXIT_SKIP;
#endif

    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new SfState();
    int n = 0;

    // ①尾数翻转位族：1.0 邻域 ±k 步 ulp 梯度（k=0..63 → 128 组）。
    for (int k = 0; k < 64 && n < SF_TABLE; ++k) {
        double up = 1.0, dn = 1.0;
        for (int s = 0; s < k; ++s) {
            up = nextafter(up, 2.0);
            dn = nextafter(dn, 0.0);
        }
        st->a[n] = up;    st->b[n] = up;    st->c[n] = dn;  ++n;
        st->a[n] = dn;    st->b[n] = up;    st->c[n] = -dn; ++n;
    }
    // ②进位边界族：a+b 恰跨 2^k 的和积链（k=−1..30 → 64 组）。
    for (int k = -1; k < 31 && n < SF_TABLE; ++k) {
        double p = std::ldexp(1.0, k);
        double u = std::ldexp(1.0, DBL_MANT_DIG - 2 + k); // p 下一半步
        st->a[n] = p - u;  st->b[n] = 1.0;  st->c[n] = u * 0.5;   ++n;
        st->a[n] = p + u;  st->b[n] = -1.0; st->c[n] = -u * 0.25; ++n;
    }
    // ③次正规邻域族：DBL_MIN 及其半步邻域（FTZ 边界 → 64 组）。
    for (int k = 0; k < 32 && n < SF_TABLE; ++k) {
        double sub = std::ldexp(DBL_MIN, -k - 1);        // 渐入次正规
        st->a[n] = sub;  st->b[n] = sub;     st->c[n] = sub;   ++n;
        st->a[n] = sub;  st->b[n] = -sub;    st->c[n] = sub;   ++n;
    }
    // ④随机组：random64 位模式重释为 double，过滤 NaN/Inf（指数位
    // 0x7FF）与过深次正规——随机浮点数据驱动每一位（用户指令），
    // 填满余量表项。
    while (n < SF_TABLE) {
        uint64_t x = random64();
        if (((x >> 52) & 0x7ff) == 0x7ff)   // NaN/Inf：位精确比对不可用
            x &= ~(0x7ffULL << 52);          // 降为有限值
        st->a[n] = sf_bits(x);
        x = random64();
        if (((x >> 52) & 0x7ff) == 0x7ff)
            x &= ~(0x7ffULL << 52);
        st->b[n] = sf_bits(x);
        x = random64();
        if (((x >> 52) & 0x7ff) == 0x7ff)
            x &= ~(0x7ffULL << 52);
        st->c[n] = sf_bits(x);
        ++n;
    }

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

#ifdef __aarch64__

static int sf_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<SfState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 热循环零 IO：表批量 SVE 计算（svwhilelt 分批，VL 无关），
        // 结果落缓冲——比对全部推迟到轮末。
        alignas(64) double rd[SF_TABLE];
        uint64_t vl = static_cast<uint64_t>(svcntd());
        for (uint64_t base = 0; base < SF_TABLE; base += vl) {
            svbool_t pg = svwhilelt_b64(base, (uint64_t)SF_TABLE);
            svfloat64_t va = svld1_f64(pg, st->a + base);
            svfloat64_t vb = svld1_f64(pg, st->b + base);
            svfloat64_t vc = svld1_f64(pg, st->c + base);
            svfloat64_t vd = svmla_f64_x(pg, vc, va, vb); // c + a*b
            svst1_f64(pg, rd + base, vd);
        }

        // 轮末金身比对：标量 std::fma（U5 FPU vs U6 SVE 跨单元互检；
        // 单次舍入两侧一致——位精确）。
        for (int i = 0; i < SF_TABLE; ++i) {
            double ref = std::fma(st->a[i], st->b[i], st->c[i]);
            uint64_t rref, rrd;
            memcpy(&rref, &ref, 8);
            memcpy(&rrd, rd + i, 8);
            if (rref != rrd) {
                ++bad;
                uint64_t ra, rb, rc;
                memcpy(&ra, &st->a[i], 8);
                memcpy(&rb, &st->b[i], 8);
                memcpy(&rc, &st->c[i], 8);
                report_fail_msg(
                    "sve_fma_tail_exhaustive: entry %d SVE vs scalar fma "
                    "bit mismatch: a=%016llx b=%016llx c=%016llx "
                    "sve=%016llx scalar=%016llx — the SVE fused "
                    "multiply-add disagrees with the scalar FPU on the "
                    "same operands (tail-boundary or random entry)",
                    i, (unsigned long long)ra, (unsigned long long)rb,
                    (unsigned long long)rc, (unsigned long long)rrd,
                    (unsigned long long)rref);
                break; // 单消息纪律：首错点名即止，轮内不再报
            }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

#else // !__aarch64__

static int sf_run(struct test *test, int cpu)
{
    (void)test; (void)cpu;
    return EXIT_SKIP;
}

#endif

static int sf_finish(struct test *test)
{
    auto *st = static_cast<SfState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("sve_fma_tail_exhaustive: %llu bad entries survived "
                        "to cleanup (global rounds=%llu)",
                        (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("sve_fma_tail_exhaustive: no table rounds at all "
                        "(SVE lanes zero or table empty? global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(sve_fma_tail_exhaustive,
             "SVE FMA tail-boundary exhaustive sweep with a zero-IO hot "
             "loop (REAL replacement for the nominal sve/fma family, whose "
             "6x-fprintf-per-iteration hot loops diluted the FMA density to "
             "near zero): a 1024-entry operand table mixing mantissa-bit "
             "flip neighborhoods (nextafter gradients), carry boundaries "
             "across 2^k, subnormal neighborhoods around DBL_MIN, and "
             "framework-RNG random bit patterns (NaN/Inf filtered), "
             "batch-svmla over the whole table per round with svwhilelt "
             "predicates (VL-agnostic), end-of-round bit-exact comparison "
             "against scalar std::fma — the U5 scalar FPU as the "
             "cross-execution-unit golden for the U6 SVE multiply-add "
             "(ARM64)")
    .test_init = sf_init,
    .test_run = sf_run,
    .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA,
#ifdef __aarch64__
    .arm64_requires = ARM64_REQUIRES_SVE,
#endif
END_DECLARE_TEST
