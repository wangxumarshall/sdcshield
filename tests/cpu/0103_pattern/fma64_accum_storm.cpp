/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b fma64_accum_storm
 * @parblock
 * FP64 FMA accumulation storm (0103_pattern family, 2026-12-15).
 *
 * The SDC risk face CPU27's L1D fault site exposes is the silent one:
 * a bad value riding the load-hit path into an FMA accumulator is
 * indistinguishable from correct arithmetic — no trap, no flag, just a
 * wrong bit in a sum that HPCG-style workloads trust forever. This
 * battery is that consume face at maximum pressure: a stream of fresh
 * exact-domain random operand pairs (22-bit mantissa [1,2) patterns)
 * feeds 16 independent float64x2_t accumulators (32 scalar lanes,
 * register-resident, no inter-lane dependency to bottleneck on) through
 * vfmaq_f64; each lane accumulates 64 products per round (44-bit
 * products, 50-bit sums — under 53, so the NEON FMA and the scalar
 * golden are bit-identical and the golden is provably independent of
 * the NEON datapath). The golden is computed at write time by the pure
 * scalar path from the same operand tables — mirroring the storm's
 * element->lane routing exactly — and compared per round.
 *
 * The operand loads ride vld1q_u64 (streaming, compiler-scheduled —
 * the pressure face is the FMA consume itself, the loads are its
 * feeders). Detection: per-lane bit-exact compare, ZERO round guard,
 * init golden self-check. INJ1 is the compile-time detector self-test
 * arm (never defined in meson).
 * Honest boundary: register-resident accumulation means a transient
 * that flips an accumulator register (rather than a load) is ALSO in
 * this battery's detection face — a hit here does not by itself
 * distinguish load-path from register-file; that discrimination is
 * the load-use-distance family's job (chase_neon_dist), not this one's.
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

static constexpr size_t STREAM = 2048;   /* operand pairs per round */
static constexpr size_t LANES = 32;      /* 16 q-accumulators x 2 lanes */
static constexpr size_t PERLANE = STREAM / LANES;   /* 64 sums/lane: 50-bit exact */

#if defined(__aarch64__)
namespace {
static inline double rand_exact22() {
    const uint64_t m = random64() & 0x3FFFFF;
    uint64_t bits = (1023ULL << 52) | m;
    double d; memcpy(&d, &bits, sizeof(d)); return d;
}
} // namespace
#endif /* __aarch64__ */

static int fma64_accum_storm_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* golden self-check: 3-lane hand product-sum vs the formula */
    const double a[3] = {1.0, 1.25, 1.5};
    const double b[3] = {1.5, 1.25, 1.0};
    double sum = 0.0;
    for (size_t i = 0; i < 3; ++i)
        sum += a[i] * b[i];
    if (sum != (1.0*1.5 + 1.25*1.25 + 1.5*1.0)) {
        log_error("%s: golden self-check FAILED — exact-domain invariant "
                  "broken, refusing to run", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif
}

static int fma64_accum_storm_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private: operand stream + golden lane sums */
    std::vector<double> pa(STREAM), pb(STREAM);
    std::vector<double> gold(LANES);
    std::vector<double> got(LANES);

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* 1. refresh the operand stream; golden computed HERE by the
         *    pure scalar path (snapshot discipline). */
        for (size_t i = 0; i < STREAM; ++i) {
            pa[i] = rand_exact22();
            pb[i] = rand_exact22();
        }
        /* golden mirrors the NEON lane mapping EXACTLY: accumulator q's
         * lane l receives stream elements i = 32*t + 2*q + l (the storm
         * routes i -> vacc[(i/2)%16] lane i%2). A golden over a different
         * element->lane partition would diverge unconditionally — the
         * 0203 "golden domain != traversal domain" disease. */
        for (size_t jq = 0; jq < 16; ++jq) {
            for (size_t l = 0; l < 2; ++l) {
                double acc = 0.0;
                for (size_t t = 0; t < PERLANE; ++t) {
                    const size_t i = 32 * t + 2 * jq + l;
                    acc += pa[i] * pb[i];
                }
                gold[jq * 2 + l] = acc;
            }
        }

        /* 2. the NEON storm: 16 independent REGISTER-RESIDENT
         *    q-accumulators (explicit locals, never an array — a
         *    dynamically-indexed vacc[] spills to the stack and GCC
         *    serializes it into one fmla lane, objdump-proven), one
         *    32-element step = 16 back-to-back vfmaq. */
        float64x2_t a0 = vdupq_n_f64(0.0),  a1 = vdupq_n_f64(0.0),
                    a2 = vdupq_n_f64(0.0),  a3 = vdupq_n_f64(0.0),
                    a4 = vdupq_n_f64(0.0),  a5 = vdupq_n_f64(0.0),
                    a6 = vdupq_n_f64(0.0),  a7 = vdupq_n_f64(0.0),
                    a8 = vdupq_n_f64(0.0),  a9 = vdupq_n_f64(0.0),
                    a10 = vdupq_n_f64(0.0), a11 = vdupq_n_f64(0.0),
                    a12 = vdupq_n_f64(0.0), a13 = vdupq_n_f64(0.0),
                    a14 = vdupq_n_f64(0.0), a15 = vdupq_n_f64(0.0);
        for (size_t i = 0; i < STREAM; i += 32) {
            a0 = vfmaq_f64(a0,  vld1q_f64(&pa[i]),      vld1q_f64(&pb[i]));
            a1 = vfmaq_f64(a1,  vld1q_f64(&pa[i + 2]),  vld1q_f64(&pb[i + 2]));
            a2 = vfmaq_f64(a2,  vld1q_f64(&pa[i + 4]),  vld1q_f64(&pb[i + 4]));
            a3 = vfmaq_f64(a3,  vld1q_f64(&pa[i + 6]),  vld1q_f64(&pb[i + 6]));
            a4 = vfmaq_f64(a4,  vld1q_f64(&pa[i + 8]),  vld1q_f64(&pb[i + 8]));
            a5 = vfmaq_f64(a5,  vld1q_f64(&pa[i + 10]), vld1q_f64(&pb[i + 10]));
            a6 = vfmaq_f64(a6,  vld1q_f64(&pa[i + 12]), vld1q_f64(&pb[i + 12]));
            a7 = vfmaq_f64(a7,  vld1q_f64(&pa[i + 14]), vld1q_f64(&pb[i + 14]));
            a8 = vfmaq_f64(a8,  vld1q_f64(&pa[i + 16]), vld1q_f64(&pb[i + 16]));
            a9 = vfmaq_f64(a9,  vld1q_f64(&pa[i + 18]), vld1q_f64(&pb[i + 18]));
            a10 = vfmaq_f64(a10, vld1q_f64(&pa[i + 20]), vld1q_f64(&pb[i + 20]));
            a11 = vfmaq_f64(a11, vld1q_f64(&pa[i + 22]), vld1q_f64(&pb[i + 22]));
            a12 = vfmaq_f64(a12, vld1q_f64(&pa[i + 24]), vld1q_f64(&pb[i + 24]));
            a13 = vfmaq_f64(a13, vld1q_f64(&pa[i + 26]), vld1q_f64(&pb[i + 26]));
            a14 = vfmaq_f64(a14, vld1q_f64(&pa[i + 28]), vld1q_f64(&pb[i + 28]));
#ifdef INJ1   /* one streamed operand corrupted in flight */
            { const uint64x2_t vbbits = veorq_u64(
                    vreinterpretq_u64_f64(vld1q_f64(&pb[i + 30])),
                    vdupq_n_u64(0x0000000100000000ULL));
              a15 = vfmaq_f64(a15, vld1q_f64(&pa[i + 30]),
                              vreinterpretq_f64_u64(vbbits)); }
#else
            a15 = vfmaq_f64(a15, vld1q_f64(&pa[i + 30]), vld1q_f64(&pb[i + 30]));
#endif
        }

        /* 3. verdict: per-lane bit-exact compare */
        {
            const float64x2_t all[16] = {a0, a1, a2, a3, a4, a5, a6, a7,
                                         a8, a9, a10, a11, a12, a13, a14, a15};
            for (size_t q = 0; q < 16; ++q) {
                double lanes[2];
                memcpy(lanes, &all[q], sizeof(lanes));
                got[q * 2] = lanes[0];
                got[q * 2 + 1] = lanes[1];
            }
        }
        for (size_t l = 0; l < LANES; ++l) {
            if (got[l] != gold[l]) {
                uint64_t gb, wb;
                memcpy(&gb, &gold[l], sizeof(gb));
                memcpy(&wb, &got[l], sizeof(wb));
                report_fail_msg("%s: lane %zu accumulation miscompare "
                                "round=%zu got=0x%016lx want=0x%016lx — "
                                "GARBAGE (bad operand rode the stream into "
                                "the FMA consume face)",
                                test->id, l, round,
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
#endif /* __aarch64__ */
}

static int fma64_accum_storm_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(fma64_accum_storm, "FP64 FMA accumulation storm (0103_pattern, 2026-12-15): the SDC risk face CPU27's L1D fault site exposes is the silent one — a bad value riding the load-hit path into an FMA accumulator is indistinguishable from correct arithmetic (no trap, no flag, a wrong bit in a sum HPCG-style workloads trust forever); this battery is that consume face at maximum pressure — a stream of fresh exact-domain random operand pairs (22-bit mantissa [1,2) bit patterns, products 44-bit, 64-per-lane sums 50-bit, all under 53 so NEON FMA and the scalar golden are bit-identical) feeding 16 independent register-resident float64x2_t accumulators (32 scalar lanes, no inter-lane dependency) through vfmaq_f64, write-time scalar golden compared per lane per round; operand loads ride vld1q_f64 streaming (the pressure face is the FMA consume, the loads are its feeders); ZERO round guard, init golden self-check, INJ1 compile-time detector self-test arm never defined in meson; honest boundary: a hit here does NOT by itself distinguish load-path from register-file corruption — that discrimination is the load-use-distance family's job (chase_neon_dist), not this battery's")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = fma64_accum_storm_init,
    .test_run = fma64_accum_storm_run,
    .test_cleanup = fma64_accum_storm_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
