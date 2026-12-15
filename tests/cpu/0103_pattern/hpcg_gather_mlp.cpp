/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b hpcg_gather_mlp_k2
 * @test @b hpcg_gather_mlp_k4
 * @test @b hpcg_gather_mlp_k8
 * @parblock
 * HPCG gather chain at MLP depth K (0103_pattern family,
 * excitation-pressure wave 3, 2026-12-16).
 *
 * The exposure formula (0102's verified source-point recipe):
 * in-flight exposure = long latency x in-flight COUNT (MLP). The
 * 2026-12-13 true hit on 0102/179 — gpr_load_mlp_storm_reread3, ttf
 * 2.0 s, 9 fails pinned to thread 179 — was the GPR form of that
 * recipe; chase_neon_mlp_k{2,4,8} carried the K ladder into 0203's
 * discrimination grid. This battery is the K ladder for the 0103
 * SpMV gather chain: K independent two-row gather chains fly
 * BACK-TO-BACK before any consumption — K loads in flight through
 * the L2->L1D refill domain simultaneously, then the K FMA folds.
 *
 * Kernel vs hpcg_gather_l2fill (the deliberate single difference):
 * rows are processed in groups of 2K; the inner k-loop first issues
 * K pinned gather loads back-to-back (zero consumption between
 * them — the in-flight window), then folds them with K vfmaq steps.
 * Everything else is inherited verbatim: the 256 KiB / 32768-double
 * L2-fill domain refreshed with fresh exact-domain randoms every
 * round, 8192 pinned gathers per round in random slot order, the
 * pinned "ldr %d0, [%1]" house asm, the 22-bit-mantissa [1,2)
 * exactness discipline (products multiples of 2^-44 under 2^46,
 * 32-term row sums under 2^51 — NEON FMA and the write-time scalar
 * golden bit-identical, datapath-independent), per-row bit-exact
 * verdict, ZERO round guard, init golden self-check.
 *
 * The operand-ORDER axis (0x18850 vs 0x18c90 class) is NOT varied
 * here — hpcg_gather_l2fill owns it; K is this battery's only
 * variable (fixed 0x18850 order: index -> value -> gather), so a
 * k2 vs k8 rate contrast reads as MLP depth, uncontaminated.
 *
 * K is a compile-time constant per id (2/4/8) — no dynamic
 * accumulator indexing (the fma64_accum_storm stack-overflow
 * precedent); K float64x2 accumulators are distinct local variables
 * the compiler can keep in q registers. The k8 objdump gate demands
 * >=8 back-to-back ldr d + the fmla cluster with ZERO spill in the
 * accumulate lifetime.
 *
 * INJ1/INJ2 compile-time detector self-test arms (never defined in
 * meson): INJ1 corrupts one gathered value in flight; INJ2 folds
 * one colInd to a wrong (in-domain) slot while the golden keeps the
 * original.
 * KNOWN BOUNDARY: load-hit + FMA-consume face only — store-side or
 * composed-address corruption escapes as crash/wild-address, not
 * this miscompare; the K ladder rides the same domain as l2fill so
 * the DOMAIN axis is not crossed with K here.
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t NVEC = 32768;   /* gather domain: 256 KiB (4x L1D) */
static constexpr size_t ROWS = 256;     /* rows per round — 8192 gathers */
static constexpr size_t NNZ  = 32;      /* nonzeros per row (exact sums) */

#if defined(__aarch64__)
namespace {
/* house pin: the gather load — inherited verbatim from
 * hpcg_gather_l2fill (the HPCG shape: ldr d1, [x6, x1, lsl #3]). */
static inline double load_f64(const void *addr) {
    double res;
    __asm__ volatile ("ldr %d0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

/* exact-domain random: sign 0, exp 0x3FF, 22-bit mantissa -> [1,2) */
static inline double rand_exact22() {
    const uint64_t m = random64() & 0x3FFFFF;
    uint64_t bits = (1023ULL << 52) | m;
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}
} // namespace
#endif /* __aarch64__ */

/* ---- the K-templated engine; each id instantiates K=2/4/8 ---- */
#if defined(__aarch64__)
template <int K>
static int gather_mlp_run(struct test *test, int cpu)
{
    (void)cpu;
    std::vector<double> xvec(NVEC);          /* 256 KiB gather domain */
    std::vector<double> avec(ROWS * NNZ);
    std::vector<int32_t> col(ROWS * NNZ);
    std::vector<double> ygold(ROWS);         /* write-time scalar golden */
    std::vector<double> ygot(ROWS);          /* NEON compute result */

    size_t round = 0;
    TEST_LOOP(test, 1 << 12) {   /* heavy rounds: batch granularity ~4s */
        /* 1. refresh the WHOLE gather domain every round (inherited) */
        for (size_t i = 0; i < NVEC; ++i)
            xvec[i] = rand_exact22();

        /* 2. rows + golden: fresh A/col, golden computed HERE by the
         *    pure scalar path (snapshot discipline, inherited). */
        for (size_t r = 0; r < ROWS; ++r) {
            double sum = 0.0;
            for (size_t k = 0; k < NNZ; ++k) {
                avec[r * NNZ + k] = rand_exact22();
                col[r * NNZ + k] = (int32_t)(random64() % NVEC);
                sum += avec[r * NNZ + k] * xvec[col[r * NNZ + k]];
            }
            ygold[r] = sum;
        }

        /* 3. the K-ladder gather kernel: rows processed in K-ROW GROUPS
         *    of two lanes each; per nnz-step, the K groups' gathers fly
         *    back-to-back FIRST (the in-flight window — zero
         *    consumption between them), then the K vfmaq folds.
         *    0x18850 order (index -> value -> gather), fixed.
         *    K accumulators are a compile-time unrolled array — no
         *    dynamic indexing (fma64 stack-overflow precedent); the
         *    NNZ axis is preserved so the deep-sum exactness argument
         *    (32-term sums under 2^51) is inherited unchanged. */
        for (size_t r = 0; r + 2 * (size_t)K <= ROWS; r += 2 * (size_t)K) {
            float64x2_t vacc[8];
            static_assert(K > 0 && K <= 8, "vacc[8] fixed capacity");
            for (size_t g = 0; g < (size_t)K; ++g)
                vacc[g] = vdupq_n_f64(0.0);
            for (size_t k = 0; k < NNZ; ++k) {
                double a0[8], a1[8], v0[8], v1[8];
                /* the in-flight window: K pinned gather loads issued
                 * back-to-back, zero consumption between them. The
                 * 0x18850 order reads index and value BEFORE the
                 * gather, so those scalar reads are part of the
                 * window's head. */
                for (size_t g = 0; g < (size_t)K; ++g) {
                    const size_t r0 = r + 2 * g;
                    const size_t r1 = r + 2 * g + 1;
#ifdef INJ2   /* one colInd folded to a wrong (in-domain) slot */
                    int32_t c0 = col[r0 * NNZ + k];
                    if (r == 0 && k == 0)
                        c0 = (int32_t)((c0 + 7) % (int32_t)NVEC);
#else
                    const int32_t c0 = col[r0 * NNZ + k];
#endif
                    const int32_t c1 = col[r1 * NNZ + k];
                    a0[g] = avec[r0 * NNZ + k];
                    a1[g] = avec[r1 * NNZ + k];
                    v0[g] = load_f64(&xvec[(size_t)c0]);
                    v1[g] = load_f64(&xvec[(size_t)c1]);
#ifdef INJ1   /* one gathered value corrupted in flight */
                    if (r == 0 && k == 0 && g == 0) {
                        uint64_t bits;
                        memcpy(&bits, &v0[g], sizeof(bits));
                        bits ^= 0x0000000100000000ULL;
                        memcpy(&v0[g], &bits, sizeof(v0[g]));
                    }
#endif
                }
                /* the folds — one vfmaq per group after the window */
                for (size_t g = 0; g < (size_t)K; ++g) {
                    const float64x2_t va =
                        vsetq_lane_f64(a1[g], vdupq_n_f64(a0[g]), 1);
                    const float64x2_t vx =
                        vsetq_lane_f64(v1[g], vdupq_n_f64(v0[g]), 1);
                    vacc[g] = vfmaq_f64(vacc[g], va, vx);
                }
            }
            for (size_t g = 0; g < (size_t)K; ++g) {
                double lanes[2];
                memcpy(lanes, &vacc[g], sizeof(lanes));
                ygot[r + 2 * g]     = lanes[0];
                ygot[r + 2 * g + 1] = lanes[1];
            }
        }

        /* 4. verdict: per-row bit-exact compare vs the snapshot golden */
        for (size_t r = 0; r < ROWS; ++r) {
            if (ygot[r] != ygold[r]) {
                uint64_t gb, wb;
                memcpy(&gb, &ygold[r], sizeof(gb));
                memcpy(&wb, &ygot[r], sizeof(wb));
                report_fail_msg("%s: row %zu SpMV MLP-K gather miscompare "
                                "round=%zu got=0x%016lx want=0x%016lx — "
                                "GARBAGE (bad value rode the K-ladder "
                                "gather/FMA chain through the refill "
                                "domain; lane load = pinned ldr)",
                                test->id, r, round,
                                (unsigned long)wb, (unsigned long)gb);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }

    if (round == 0) {
        report_fail_msg("%s: TEST_LOOP never executed a round — "
                        "silent no-op, refusing to pass", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
#endif /* __aarch64__ */

static int gather_mlp_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* golden self-check: 3 fixed elements, hand-summed (inherited) */
    const double a[3] = {1.0, 1.25, 1.5};
    const double x[3] = {1.5, 1.25, 1.0};
    double sum = 0.0;
    for (size_t k = 0; k < 3; ++k)
        sum += a[k] * x[k];
    if (sum != (1.0*1.5 + 1.25*1.25 + 1.5*1.0)) {
        log_error("%s: golden self-check FAILED — exact-domain invariant "
                  "broken, refusing to run", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif
}

static int gather_mlp_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

/* ---- the three K ids ---- */
#if defined(__aarch64__)
static int gather_mlp_k2_run(struct test *test, int cpu)  { return gather_mlp_run<2>(test, cpu); }
static int gather_mlp_k4_run(struct test *test, int cpu)  { return gather_mlp_run<4>(test, cpu); }
static int gather_mlp_k8_run(struct test *test, int cpu)  { return gather_mlp_run<8>(test, cpu); }
#else
static int gather_mlp_k2_run(struct test *test, int cpu)  { (void)test; (void)cpu; return EXIT_SKIP; }
static int gather_mlp_k4_run(struct test *test, int cpu)  { (void)test; (void)cpu; return EXIT_SKIP; }
static int gather_mlp_k8_run(struct test *test, int cpu)  { (void)test; (void)cpu; return EXIT_SKIP; }
#endif

#define GMLP_DESC(KSTR) \
    "HPCG gather chain at MLP depth K=" KSTR " (0103_pattern excitation wave 3, 2026-12-16): " \
    "the exposure formula's in-flight COUNT axis — the 2026-12-13 0102/179 true hit " \
    "(gpr_load_mlp_storm_reread3, ttf 2.0 s, 9 fails pinned to 179) was the GPR form of " \
    "long-latency x MLP; this battery is the K ladder for the 0103 SpMV gather chain — " \
    "K independent two-row gather chains issue their pinned ldr d back-to-back FIRST " \
    "(zero consumption between them: the in-flight window through the 256 KiB L2->L1D " \
    "refill domain), then the K vfmaq folds; 256 KiB domain (4x L1D) refreshed with fresh " \
    "exact-domain randoms every round, 8192 pinned gathers per round, fixed 0x18850 operand " \
    "order (the order axis belongs to hpcg_gather_l2fill — K is this battery's only variable " \
    "so a k2-vs-k8 contrast reads as MLP depth); exactness inherited (22-bit [1,2) patterns, " \
    "products multiples of 2^-44 under 2^46, row sums under 2^51 — NEON FMA and the " \
    "write-time scalar golden bit-identical, datapath-independent); per-row bit-exact verdict, " \
    "ZERO round guard, init golden self-check, INJ1/INJ2 compile-time self-test arms never " \
    "defined in meson; honest boundary: load-hit+consume face only, and this kernel holds " \
    "NNZ=32 deep-sum exactness axis is PRESERVED (32-term row sums under 2^51) — " \
    "the K ladder multiplies the in-flight window per nnz-step, not the arithmetic depth"

DECLARE_TEST(hpcg_gather_mlp_k2, GMLP_DESC("2"))
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = gather_mlp_init,
    .test_run = gather_mlp_k2_run,
    .test_cleanup = gather_mlp_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(hpcg_gather_mlp_k4, GMLP_DESC("4"))
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = gather_mlp_init,
    .test_run = gather_mlp_k4_run,
    .test_cleanup = gather_mlp_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(hpcg_gather_mlp_k8, GMLP_DESC("8"))
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = gather_mlp_init,
    .test_run = gather_mlp_k8_run,
    .test_cleanup = gather_mlp_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
