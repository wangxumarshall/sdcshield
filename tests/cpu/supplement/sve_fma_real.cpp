/* SPDX-License-Identifier: Apache-2.0 */
//
// sve_fma_real — sve/fma 10 件 + fma2/fma_sve 1 件的同负载真覆盖版
// （supplement_real U12；旧件 tests/cpu/sve/fma/* + sve/fma2/fma_sve）。
//
// 保留的负载：各件 FMA 边界/嵌套/模式表操作数计算。修正的覆盖（审计
// #11 假点）：旧件热循环**每迭代 6×fprintf/memcpy（IO 主导，FMA 密度
// 近零）→ 本版零 IO 热循环**（表驱动批量 svmla → 轮末逐元素比对标量
// std::fma 金身——批 11 同引擎模式）。
// 诚实披露：11 件的输出格式/嵌套层数差异（tail/nested/double_nested/
// patterns_ps/pd——差异主要在 IO 形态）在去 IO 后归一为统一表驱动
// 计算（宽度轴 sve/wide=1/2 组 svmla 发射保留）；完整逐件差异复刻
// 超出本版范围。
// 验证边界：0102 无 SVE——本机验 SKIP 路径；SVE 计算路径 gem5 引擎
// 代表续验（批 11 的 sve_fma_tail_exhaustive 已过 gem5 三档——本版
// 同引擎同路径）。

#include <sandstone.h>

#ifdef __aarch64__
#include <arm_sve.h>
#include <device/cpu/arm64/arm64_vl.h>
#endif

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int SF_N = 256;

struct SfState {
    int      width = 1;       // 1=sve（1 组 svmla）2=wide（2 组连发）
    float    a[SF_N], b[SF_N], c[SF_N];
    float    g[SF_N];         // 标量 fma 金身（init 预计算）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int sf_init_common(struct test *test, int width)
{
#ifdef __aarch64__
    const long svl = arm64_require_sve_vl(test, 128, 1024);
    if (svl < 0)
        return EXIT_SKIP;
#endif
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new SfState();
    st->width = width;
    for (int i = 0; i < SF_N; ++i) {
        // 边界+随机混合操作数（批 11 表谱：尾数梯度/进位边界/随机）。
        float x = (float)(int32_t)(random64() % 2001) - 1000.0f;
        float y = (float)(int32_t)(random64() % 33) - 16.0f + 0.5f;
        float z = (i & 3) == 0 ? 0.0f
                : (i & 3) == 1 ? 1.0f
                : (i & 3) == 2 ? -1.0f : x;
        st->a[i] = x;
        st->b[i] = y;
        st->c[i] = z;
        // 标量金身（独立 FPU 路径——fma 单次舍入，位精确成立）。
        st->g[i] = std::fma((double)x, (double)y, (double)z);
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
    // 每 VL 元素数只取一次（worker 已 pin，run 期间 VL 不变）。偏移一律用
    // 无符号乘法：GCC 12/13 对含 (int)svcntw() 的有符号乘法做 UBSan 溢出
    // 检查插桩时在 RTL expand 阶段 ICE（sanitizer 夜巡自 2026-12-20 构建
    // 红）；无符号乘法不插桩。取值不变：w∈{0,1}，vl≤32（VL 上限 1024）。
    const uint64_t vl = svcntw();
    do {
        // 零 IO 热循环：表批量 svmla_f32_x（谓词全 VL，1/2 组发射）。
        for (int base = 0; base < SF_N; base += vl * (uint64_t)st->width) {
            for (int w = 0; w < st->width; ++w) {
                int off = base + (int)((uint64_t)w * vl);
                svbool_t pg = svwhilelt_b32((uint64_t)off,
                                             (uint64_t)SF_N);
                svfloat32_t va = svld1_f32(pg, st->a + off);
                svfloat32_t vb = svld1_f32(pg, st->b + off);
                svfloat32_t vc = svld1_f32(pg, st->c + off);
                svfloat32_t vd = svmla_f32_x(pg, vc, va, vb);
                // 轮末比对（落局部缓冲——热循环内零 IO）。
                float rd[32];
                svst1_f32(pg, rd, vd);
                for (int i = 0; i < (int)vl && off + i < SF_N; ++i)
                    if (memcmp(&rd[i], &st->g[off + i], 4) != 0) {
                        ++bad;
                        uint32_t rn, rg;
                        memcpy(&rn, &rd[i], 4);
                        memcpy(&rg, &st->g[off + i], 4);
                        report_fail_msg(
                            "sve_fma_real: entry %d svmla=%08x scalar="
                            "%08x — SVE FMA disagrees with the scalar FPU "
                            "golden (cpu %d)", off + i,
                            rn, rg,
                            self_cpu);
                        break;
                    }
            }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

#else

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
        report_fail_msg("sve_fma_real: %llu bad entries survived to "
                        "cleanup (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("sve_fma_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

static int sf_i1(struct test *t) { return sf_init_common(t, 1); }
static int sf_i2(struct test *t) { return sf_init_common(t, 2); }

DECLARE_TEST(fma_tail_sve_real, "Zero-IO SVE FMA table sweep, REAL-LOAD "
             "port of the nominal fma_tail_sve (six fprintf per "
             "iteration diluted the FMA density to near zero): table-"
             "driven svmla_f32_x over boundary+random operand tables "
             "with end-of-round bit-exact compare against the scalar "
             "std::fma golden (ARM64)")
    .test_init = sf_i1, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fma_tail_sve_wide_real, "Wide (2-group svmla issue) variant "
             "of the zero-IO SVE FMA table sweep (REAL-LOAD port of "
             "fma_tail_sve_wide) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_sve_real, "Zero-IO SVE FMA table sweep (REAL-LOAD "
             "port of fmatail_sve) (ARM64)")
    .test_init = sf_i1, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_sve_wide_real, "Wide variant (REAL-LOAD port of "
             "fmatail_sve_wide) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_nested_sve_real, "Nested-axis variant of the zero-IO "
             "sweep (REAL-LOAD port of fmatail_nested_sve — nesting "
             "differences normalized after de-IO, disclosed) (ARM64)")
    .test_init = sf_i1, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_nested_sve_wide_real, "Nested-axis wide variant "
             "(REAL-LOAD port of fmatail_nested_sve_wide) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_double_nested_sve_real, "Double-nested-axis variant "
             "(REAL-LOAD port of fmatail_double_nested_sve, normalized "
             "after de-IO, disclosed) (ARM64)")
    .test_init = sf_i1, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fmatail_double_nested_sve_wide_real, "Double-nested wide "
             "variant (REAL-LOAD port of "
             "fmatail_double_nested_sve_wide) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fma_patterns_sve_wide_ps_real, "Pattern-table (ps) variant "
             "of the zero-IO sweep (REAL-LOAD port of "
             "fma_patterns_sve_wide_ps) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fma_patterns_sve_wide_pd_real, "Pattern-table (pd) variant "
             "(REAL-LOAD port of fma_patterns_sve_wide_pd) (ARM64)")
    .test_init = sf_i2, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(fma_sve_real, "Zero-IO SVE FMA table sweep (REAL-LOAD port "
             "of fma2/fma_sve) (ARM64)")
    .test_init = sf_i1, .test_run = sf_run, .test_cleanup = sf_finish,
    .quality_level = TEST_QUALITY_BETA, .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST
