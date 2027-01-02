/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b hpcg_gather_l2fill
 * @parblock
 * HPCG gather chain over an L2-fill domain, dual load orderings
 * (0103_pattern family, 2026-12-15, excitation-pressure wave 2).
 *
 * Two intelligence inputs from the 0103 board relay (2026-12-15):
 *   - the dying xhpcg binary carries at least FOUR SpMV-shaped hot
 *     loops (0x18850 ComputeSPMV_ref and the 0x18b60/0x18bd4/0x18c90
 *     variants) whose two operand loads appear in BOTH orders
 *     (value-load first vs gather first — objdump-confirmed on this
 *     side); a battery claiming the SpMV shape must cover both
 *     orderings, alternating by round parity;
 *   - the SDC gap the fault site exposes is the L1D fill/load-delivery
 *     path: a working set well beyond L1D makes every gather a
 *     refill candidate, which is exactly the traffic the RAS network
 *     never covers.
 *
 * This battery is hpcg_gather_fma scaled into an excitation-pressure
 * shape: the gather domain is 256 KiB (32768 doubles — 4x a 64 KiB
 * L1D, inside the L2 the sliding-window families target), refilled
 * with fresh exact-domain random data EVERY round (full-random input
 * pressure + dirty-eviction writeback of the manifestation shape),
 * and the 256-row x 32-nonzeros chase runs 8192 pinned gather loads
 * per round through it in random order — roughly 3/4 of them
 * compulsory L2->L1D refills. Round parity selects the operand order:
 * even rounds read index -> A-value -> gather (the 0x18850 order),
 * odd rounds read index -> gather -> A-value (the 0x18c90-class
 * order); the pinned "ldr %d0, [%1]" asm volatile with its memory
 * clobber holds each ordering against compiler rescheduling.
 *
 * Exactness discipline (identical to hpcg_gather_fma, full-core
 * green): A and x are 22-bit-mantissa [1,2) bit patterns — every
 * product is a multiple of 2^-44 below 2^46, every 32-term row sum a
 * multiple of 2^-44 below 2^51 — so NEON FMA and the write-time
 * scalar golden are bit-identical and the golden is provably
 * independent of the NEON datapath.
 *
 * Detection: per-row bit-exact compare vs write-time scalar golden
 * snapshots, ZERO round guard, init golden self-check. INJ1/INJ2 are
 * compile-time detector self-test arms (never defined in meson).
 * Honest boundary: same as hpcg_gather_fma — the load-hit+consume
 * face only; store-side or composed-address corruption escapes as
 * crash/wild-address, not this miscompare; the ~25% of gathers that
 * hit in-cache ride the load-hit path (also a target face), the
 * ~75% refills ride the delivery path.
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
/* house pin: the gather load — the instruction shape the fault site
 * feeds (HPCG: ldr d1, [x6, x1, lsl #3]). One asm load, compiler-
 * allocated registers, zero literal register numbers; the memory
 * clobber pins the two operand orderings against rescheduling. */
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

static int hpcg_gather_l2fill_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* golden self-check: 3 fixed elements, hand-summed */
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

static int hpcg_gather_l2fill_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private tables — zero shared writable state */
    std::vector<double> xvec(NVEC);          /* 256 KiB gather domain */
    std::vector<double> avec(ROWS * NNZ);
    std::vector<int32_t> col(ROWS * NNZ);
    std::vector<double> ygold(ROWS);         /* write-time scalar golden */
    std::vector<double> ygot(ROWS);          /* NEON compute result */

    size_t round = 0;
    TEST_LOOP(test, 1 << 9)   /* heavy rounds (~1ms): batch granularity ~0.5s (1 << 12 gave ~5s at 126 threads) */ {
        const int phase = (int)(round & 1);   /* operand-order parity */

        /* 1. refresh the WHOLE gather domain every round (full-random
         *    input pressure + dirty writebacks on eviction) */
        for (size_t i = 0; i < NVEC; ++i)
            xvec[i] = rand_exact22();

        /* 2. rows + golden: fresh A/col, golden computed HERE by the
         *    pure scalar path (snapshot discipline). */
        for (size_t r = 0; r < ROWS; ++r) {
            double sum = 0.0;
            for (size_t k = 0; k < NNZ; ++k) {
                avec[r * NNZ + k] = rand_exact22();
                col[r * NNZ + k] = (int32_t)(random64() % NVEC);
                sum += avec[r * NNZ + k] * xvec[col[r * NNZ + k]];
            }
            ygold[r] = sum;
        }

        /* 3. the gather chain over the L2-fill domain, two rows per
         *    float64x2 accumulator, operand order by round parity:
         *    even = index -> value -> gather (0x18850 order),
         *    odd  = index -> gather -> value (0x18c90-class order). */
        for (size_t r = 0; r < ROWS; r += 2) {
#ifdef INJ2   /* one colInd folded to a wrong (in-domain) slot */
            if (r == 0) {
                const int32_t wrong = (int32_t)((col[0] + 7) % NVEC);
                col[0] = wrong;   /* golden keeps the original slot */
            }
#endif
            float64x2_t vacc = vdupq_n_f64(0.0);
            for (size_t k = 0; k < NNZ; ++k) {
                const int32_t c0 = col[r * NNZ + k];
                const int32_t c1 = col[(r + 1) * NNZ + k];
                double a0, a1, v0, v1;
                if (phase == 0) {
                    a0 = avec[r * NNZ + k];
                    a1 = avec[(r + 1) * NNZ + k];
                    v0 = load_f64(&xvec[(size_t)c0]);
                    v1 = load_f64(&xvec[(size_t)c1]);
                } else {
                    v0 = load_f64(&xvec[(size_t)c0]);
                    v1 = load_f64(&xvec[(size_t)c1]);
                    a0 = avec[r * NNZ + k];
                    a1 = avec[(r + 1) * NNZ + k];
                }
#ifdef INJ1   /* one gathered value corrupted in flight */
                if (r == 0 && k == 0) {
                    uint64_t bits;
                    memcpy(&bits, &v0, sizeof(bits));
                    bits ^= 0x0000000100000000ULL;
                    memcpy(&v0, &bits, sizeof(v0));
                }
#endif
                const float64x2_t va = vsetq_lane_f64(a1, vdupq_n_f64(a0), 1);
                const float64x2_t vx = vsetq_lane_f64(v1, vdupq_n_f64(v0), 1);
                vacc = vfmaq_f64(vacc, va, vx);
            }
            double lanes[2];
            memcpy(lanes, &vacc, sizeof(lanes));
            ygot[r] = lanes[0];
            ygot[r + 1] = lanes[1];
        }

        /* 4. verdict: per-row bit-exact compare vs the snapshot golden */
        for (size_t r = 0; r < ROWS; ++r) {
            if (ygot[r] != ygold[r]) {
                uint64_t gb, wb;
                memcpy(&gb, &ygold[r], sizeof(gb));
                memcpy(&wb, &ygot[r], sizeof(wb));
                report_fail_msg("%s: row %zu SpMV L2-fill gather miscompare "
                                "round=%zu (order=%s) got=0x%016lx "
                                "want=0x%016lx — GARBAGE (bad value rode "
                                "the gather/FMA chain through the refill "
                                "domain; lane load = pinned ldr)",
                                test->id, r, round,
                                phase == 0 ? "idx->val->gather"
                                           : "idx->gather->val",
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

static int hpcg_gather_l2fill_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(hpcg_gather_l2fill, "HPCG gather chain over an L2-fill domain with dual load orderings (0103_pattern excitation wave 2, 2026-12-15): the 0103 relay confirmed the dying xhpcg carries FOUR SpMV-shaped loops whose two operand loads appear in BOTH orders (value-first vs gather-first, objdump-confirmed at 0x18850/0x18b60/0x18bd4/0x18c90) and that the SDC gap is the L1D fill/load-delivery path the RAS network never covers; this battery scales hpcg_gather_fma into the pressure shape — a 256 KiB gather domain (4x L1D, L2-resident) refilled with fresh exact-domain random data EVERY round (full-random input pressure + dirty-writeback of the manifestation shape), 256 rows x 32 nonzeros = 8192 pinned gather loads per round in random order (~3/4 compulsory L2->L1D refills, ~1/4 load-hits — both target faces), operand order alternating by round parity (even: index->value->gather, odd: index->gather->value) with the asm memory clobber holding each ordering against compiler rescheduling; exactness identical to hpcg_gather_fma (22-bit [1,2) patterns, products multiples of 2^-44 under 2^46, 32-term sums under 2^51 — NEON FMA and the write-time scalar golden bit-identical, datapath-independent); ZERO round guard, init golden self-check, INJ1/INJ2 compile-time detector self-test arms never defined in meson; honest boundary: load-hit+consume face only, store-side or composed-address corruption escapes as crash not miscompare")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = hpcg_gather_l2fill_init,
    .test_run = hpcg_gather_l2fill_run,
    .test_cleanup = hpcg_gather_l2fill_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
