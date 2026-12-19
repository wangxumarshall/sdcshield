/* SPDX-License-Identifier: Apache-2.0 */
//
// fp_div_sqrt_family — FP 除法/开方真覆盖（instr_cover 批 B，3 件）。
//
// 原缺口：633 清单 {sqrt, vdivps_avx512, math_avx512f} 在 ARM64 侧零
// 覆盖——NEON FDIV/FSQRT 打包形态从未被压；x87_sqrt 架构不可达（x87
// 无 ARM64 对应，工程裁定不移植——计划文档裁定表）。
//
// 3 件（NEON 对应）：
//   vdiv_family_arm（← vdivps_avx512）：vdivq_f32 + vdivq_f64 打包除法；
//   vsqrt_family_arm（← sqrt）：vsqrtq_f32 + vsqrtq_f64 打包开方；
//   math_mix_neon_arm（← math_avx512f）：混合谱 vadd/vmul/vdiv/vsqrt
//   四元链（接近原件的指令集混合形态；无 FMA——融合舍入差异不引入，
//   金身位精确成立）。
//
// 框架形态（用户指令）：init 固定随机数据全线程共享（f32/f64 各 256
// 组=64 向量×4 lane——random64 位模式重释，过滤 NaN/Inf 指数位，保留
// subnormal/零/负全谱）+ init 预计算 golden（**标量逐 lane 除/开方**——
// 与 NEON 向量单元独立的标量 FPU 金身，#373 纪律；ARM64 上 NEON fdiv/
// fsqrt 与标量 fdiv/fsqrt 同为 IEEE 正确舍入，位精确匹配成立）；
// run 每轮 NEON 计算 → u32/u64 位精确比对 golden。
//
// 检测面：NEON 向量除法/开方单元 vs 标量 FPU 双路径互检——任一 lane
// 位不等即 BAD，报文直出组号/lane/a/b/raw/golden。
// 诚实 SKIP 门：无。do-while；self_cpu 索引；cleanup 单消息对账。

#include <sandstone.h>

#include <arm_neon.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int FP_N = 256;   // 每精度组数（f32 4 lane 向量 × 64）

struct FpState {
    float    a32[FP_N], b32[FP_N];
    double   a64[FP_N], b64[FP_N];
    uint32_t g32[FP_N];    // golden（f32 位）
    uint64_t g64[FP_N];    // golden（f64 位）
    int      mode = 0;     // 0=vdiv 1=vsqrt 2=mix
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline uint32_t fp_sanitise32(uint32_t x)
{
    if (((x >> 23) & 0xff) == 0xff)      // NaN/Inf 指数位：降为有限值
        x &= ~(0xffU << 23);
    return x;
}

static inline uint64_t fp_sanitise64(uint64_t x)
{
    if (((x >> 52) & 0x7ff) == 0x7ff)
        x &= ~(0x7ffULL << 52);
    return x;
}

} // namespace

static int fp_init_common(struct test *test, int mode)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new FpState();
    st->mode = mode;
    st->ncpu = ncpu;

    for (int i = 0; i < FP_N; ++i) {
        uint32_t x = fp_sanitise32((uint32_t)random64());
        uint32_t y = fp_sanitise32((uint32_t)random64());
        memcpy(&st->a32[i], &x, 4);
        memcpy(&st->b32[i], &y, 4);
        uint64_t u = fp_sanitise64(random64());
        uint64_t v = fp_sanitise64(random64());
        memcpy(&st->a64[i], &u, 8);
        memcpy(&st->b64[i], &v, 8);
    }

    // init 预计算 golden：标量逐 lane（独立标量 FPU 路径）。
    for (int i = 0; i < FP_N; ++i) {
        double r32;
        switch (mode) {
        case 0: r32 = (double)(st->a32[i] / st->b32[i]); break;   // fdiv s
        case 1: r32 = (double)std::sqrt(st->a32[i]); break;      // fsqrt s
        default: r32 = (double)((st->a32[i] + st->b32[i]) * st->a32[i]);
                 r32 = r32 / st->b32[i];
                 r32 = std::sqrt((float)r32); break;              // mix 链
        }
        float f = (float)r32;
        memcpy(&st->g32[i], &f, 4);

        double r64;
        switch (mode) {
        case 0: r64 = st->a64[i] / st->b64[i]; break;
        case 1: r64 = std::sqrt(st->a64[i]); break;
        default: r64 = (st->a64[i] + st->b64[i]) * st->a64[i] / st->b64[i];
                 r64 = std::sqrt(r64); break;
        }
        memcpy(&st->g64[i], &r64, 8);
    }

    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int fp_init_div(struct test *t)  { return fp_init_common(t, 0); }
static int fp_init_sqrt(struct test *t) { return fp_init_common(t, 1); }
static int fp_init_mix(struct test *t)  { return fp_init_common(t, 2); }

static int fp_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<FpState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // NEON 批量计算（4 lane f32 / 2 lane f64），轮末逐位比对。
        for (int i = 0; i < FP_N; i += 4) {
            float32x4_t va = vld1q_f32(st->a32 + i);
            float32x4_t vb = vld1q_f32(st->b32 + i);
            float32x4_t vr;
            switch (st->mode) {
            case 0:  vr = vdivq_f32(va, vb); break;              // vdiv.4s
            case 1:  vr = vsqrtq_f32(va); break;                  // vsqrt.4s
            default: vr = vsqrtq_f32(vdivq_f32(vmulq_f32(vaddq_f32(va, vb), va), vb));
                     break;                                        // mix 链
            }
            float rd[4];
            vst1q_f32(rd, vr);
            for (int lane = 0; lane < 4; ++lane) {
                uint32_t r;
                memcpy(&r, &rd[lane], 4);
                if (r != st->g32[i + lane]) {
                    ++bad;
                    uint32_t pa, pb;
                    memcpy(&pa, &st->a32[i + lane], 4);
                    memcpy(&pb, &st->b32[i + lane], 4);
                    report_fail_msg(
                        "fp_div_sqrt_family: f32 entry %d lane %d: a=%08x "
                        "b=%08x neon=%08x scalar=%08x — the NEON vector "
                        "unit disagrees with the scalar FPU golden (cpu %d)",
                        i + lane, lane, pa, pb, r,
                        st->g32[i + lane], self_cpu);
                    break;
                }
            }
            if (bad)
                break;
        }
        if (bad)
            break;
        for (int i = 0; i < FP_N; i += 2) {
            float64x2_t va = vld1q_f64(st->a64 + i);
            float64x2_t vb = vld1q_f64(st->b64 + i);
            float64x2_t vr;
            switch (st->mode) {
            case 0:  vr = vdivq_f64(va, vb); break;              // vdiv.2d
            case 1:  vr = vsqrtq_f64(va); break;                  // vsqrt.2d
            default: vr = vsqrtq_f64(vdivq_f64(vmulq_f64(vaddq_f64(va, vb), va), vb));
                     break;
            }
            double rd[2];
            vst1q_f64(rd, vr);
            for (int lane = 0; lane < 2; ++lane) {
                uint64_t r;
                memcpy(&r, &rd[lane], 8);
                if (r != st->g64[i + lane]) {
                    ++bad;
                    uint64_t pa64, pb64;
                    memcpy(&pa64, &st->a64[i + lane], 8);
                    memcpy(&pb64, &st->b64[i + lane], 8);
                    report_fail_msg(
                        "fp_div_sqrt_family: f64 entry %d lane %d: a=%016llx "
                        "b=%016llx neon=%016llx scalar=%016llx — the NEON "
                        "vector unit disagrees with the scalar FPU golden "
                        "(cpu %d)",
                        i + lane, lane,
                        (unsigned long long)pa64,
                        (unsigned long long)pb64,
                        (unsigned long long)r,
                        (unsigned long long)st->g64[i + lane], self_cpu);
                    break;
                }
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

static int fp_finish(struct test *test)
{
    auto *st = static_cast<FpState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("fp_div_sqrt_family: %llu bad lanes survived to "
                        "cleanup (global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("fp_div_sqrt_family: no rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(vdiv_family_arm, "Packed FP division vdivq_f32/f64 (REAL port "
             "of the 633 vdivps_avx512, zero-covered on ARM64): shared "
             "random f32/f64 tables from init (NaN/Inf filtered, subnormals "
             "kept), scalar-FPU golden computed at init, per-round bit-exact "
             "compare of the NEON vector divide against it (ARM64)")
    .test_init = fp_init_div,
    .test_run = fp_run,
    .test_cleanup = fp_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(vsqrt_family_arm, "Packed FP square root vsqrtq_f32/f64 (REAL "
             "port of the 633 sqrt, zero-covered on ARM64): shared random "
             "tables, scalar sqrt golden, bit-exact compare (ARM64)")
    .test_init = fp_init_sqrt,
    .test_run = fp_run,
    .test_cleanup = fp_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(math_mix_neon_arm, "Mixed NEON FP chain vadd/vmul/vdiv/vsqrt "
             "(REAL port of the 633 math_avx512f — no FMA so the scalar "
             "golden is bit-exact, fusion-rounding divergence not "
             "introduced): shared random tables, scalar chain golden, "
             "per-round bit-exact compare (ARM64)")
    .test_init = fp_init_mix,
    .test_run = fp_run,
    .test_cleanup = fp_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
