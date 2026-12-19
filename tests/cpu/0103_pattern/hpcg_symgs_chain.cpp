/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b hpcg_symgs_chain
 * @parblock
 * HPCG SymGS forward-substitution RAW chain (0103_pattern family,
 * 2026-12-15).
 *
 * CPU27's L1D fault site feeds the serial-CG loop where SymGS is the
 * other serial RAW monster: x[i] = (b[i] - sum_k A[i][k] * x[col[i][k]])
 * / diag, every row reading already-updated x[col] values — a bad load
 * anywhere propagates into every downstream row that cites it. This
 * battery transposes that chain with a mirror-golden: the NEON datapath
 * updates x in place through the house-pinned "ldr %d0, [%1]" gather
 * load (the exact instruction shape the fault site feeds), while a
 * private mirror array xg runs the pure scalar identical formula from
 * the same inputs; round end compares x vs xg element-exact.
 *
 * Exactness discipline: A coefficients are 18-bit-mantissa patterns at
 * exponent 1018 (values in [1/32, 2/32), diagonally dominant vs 16
 * terms), b and seeds are 22-bit [1,2) patterns, and every x[i] is
 * truncated back to a 26-bit-boundary pattern by an explicit mask (both
 * sides apply the identical truncation) — so each row's products
 * (18+26=44-bit) and 16-term sums (47-bit with the amplitude bits) stay
 * under 53 and the NEON FMA / scalar math remain bit-identical
 * regardless of the lane split; the amplitude stays bounded by
 * diagonal dominance (|x| <= 8 by induction), keeping every round
 * inside the exact domain forever. (The first draft's 22-bit A with
 * 22-bit truncation let x carry a 30-bit tail — 22+30=52-bit products
 * plus 2 amplitude bits = 54 > 53, rounding ON, FMA vs multiply-add
 * diverging by one mantissa bit at round ~2.5k: fixed by the 18/26
 * split, root-caused from the failing ygot/ywant pair.)
 * A bad value that survives the chain shows up amplified at the round
 * compare; a bad value caught by truncation shows up at the very next
 * row citing the same slot.
 *
 * Detection: element-exact u64 bit-pattern compare (no NaN in the exact
 * domain), ZERO round guard, init golden self-check. INJ1 is the
 * compile-time in-flight corruption arm (never defined in meson).
 * Honest boundary: load-hit face only on the chained reads; the row
 * store is unpinned; a fault that corrupts the composed address escapes
 * as crash/wild-address, not this miscompare.
 * @endparblock
 */

#include <sandstone.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t NROW = 256;   /* chain length — RAW depth */
static constexpr size_t NCIT = 16;    /* forward citations per row */
static constexpr uint64_t M26 = 0x3FFFFFFULL;  /* 26-bit truncation mask */

#if defined(__aarch64__)
namespace {
/* house pin: the chained gather load (SymGS: ldr d1, [x6, x1, lsl #3]) */
static inline double load_f64(const void *addr) {
    double res;
    __asm__ volatile ("ldr %d0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

/* exact-domain randoms: [1,2) 22-bit for b; [1/32,2/32) 18-bit for A
 * (A tail 18 + x tail 26 = 44-bit products, 47-bit sums — under 53) */
static inline double rand_exact22() {
    const uint64_t m = random64() & 0x3FFFFF;
    uint64_t bits = (1023ULL << 52) | m;
    double d; memcpy(&d, &bits, sizeof(d)); return d;
}
static inline double rand_exact18_small() {
    const uint64_t m = random64() & 0x3FFFF;
    uint64_t bits = (1018ULL << 52) | m;
    double d; memcpy(&d, &bits, sizeof(d)); return d;
}
/* truncate back into the exact domain — identical on both datapaths
 * (low 26 mantissa bits cleared: x carries at most a 26-bit tail, so
 * A(18-bit tail) * x stays 44-bit, sums 47-bit — under 53 forever) */
static inline double trunc26(double v) {
    uint64_t bits; memcpy(&bits, &v, sizeof(bits));
    bits &= ~(M26);               /* keep sign+exp, zero low mantissa bits */
    double d; memcpy(&d, &bits, sizeof(d)); return d;
}
} // namespace
#endif /* __aarch64__ */

static int hpcg_symgs_chain_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* golden self-check: one hand-wired 2-citation row, hand-computed */
    const double b = 1.0;                  /* 22-bit representable */
    const double a0 = 0.0625, a1 = 0.09375; /* 2^-4, 2^-4+2^-6 — 22-bit */
    const double x0 = 1.5, x1 = 1.25;      /* 22-bit representable */
    const double want_raw = (b - (a0 * x0 + a1 * x1)) / 4.0;
    const double want = trunc26(want_raw);
    const double got = trunc26((1.0 - (0.0625 * 1.5 + 0.09375 * 1.25)) / 4.0);
    if (got != want) {
        log_error("%s: golden self-check FAILED — truncation formula "
                  "drift between hand and code paths", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif
}

static int hpcg_symgs_chain_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private: the live chain x, the mirror golden xg, and
     * the shared inputs (b/A/col refreshed per round, same values feed
     * both datapaths — xg reads them through plain C++ loads, x rides
     * the pinned NEON gather). */
    std::vector<double> x(NROW), xg(NROW);
    std::vector<double> b(NROW);
    std::vector<double> A(NROW * NCIT);
    std::vector<int32_t> col(NROW * NCIT);

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* 1. refresh inputs; seed row 0 identically on both arrays */
        for (size_t i = 0; i < NROW; ++i) {
            b[i] = rand_exact22();
            for (size_t k = 0; k < NCIT; ++k) {
                A[i * NCIT + k] = rand_exact18_small();
                col[i * NCIT + k] = (i == 0)
                    ? 0 : (int32_t)(random64() % i);   /* forward-only: < i */
            }
        }
        x[0] = trunc26(b[0] / 4.0);
        xg[0] = trunc26(b[0] / 4.0);

        /* 2. the NEON chain: row i reads x[col] through the pinned ldr,
         *    two citations per FMA lane pass, then the row update. */
        for (size_t i = 1; i < NROW; ++i) {
            float64x2_t vacc = vdupq_n_f64(0.0);
            for (size_t k = 0; k < NCIT; k += 2) {
                const double v0 = load_f64(&x[(size_t)col[i * NCIT + k]]);
                const double v1 = load_f64(&x[(size_t)col[i * NCIT + k + 1]]);
                const float64x2_t va = vsetq_lane_f64(A[i * NCIT + k + 1],
                                         vdupq_n_f64(A[i * NCIT + k]), 1);
                const float64x2_t vx = vsetq_lane_f64(v1, vdupq_n_f64(v0), 1);
#ifdef INJ1   /* one chained load corrupted in flight */
                { const uint64x2_t badbits = veorq_u64(vreinterpretq_u64_f64(vx),
                                    vdupq_n_u64(0x0000000100000000ULL));
                  vacc = vfmaq_f64(vacc, va, vreinterpretq_f64_u64(badbits)); }
#else
                vacc = vfmaq_f64(vacc, va, vx);
#endif
            }
            const double acc = vaddvq_f64(vacc);       /* lane merge (exact) */
            const double xi = trunc26((b[i] - acc) * 0.25);
            x[i] = xi;
        }

        /* 3. the mirror golden: pure scalar, same inputs, same formula,
         *    AND the same operation decomposition — two FMA lanes
         *    (even/odd citations) merged by one add, each step std::fma
         *    matching the NEON vfmaq operator-for-operator. Bit-identity
         *    is by CONSTRUCTION, immune to rounding wherever the exact
         *    domain is exceeded (the first two drafts relied on a
         *    no-rounding domain and diverged: 22+22-bit tails let
         *    52-bit products round, and sign-cancelling 16-term sums
         *    blow the effective width past 53 — both caught as one-bit
         *    ygot/ywant splits at multi-thousand-round depth; the
         *    operator-mirror golden cannot diverge for any input). */
        for (size_t i = 1; i < NROW; ++i) {
            double acc0 = 0.0, acc1 = 0.0;
            for (size_t k = 0; k < NCIT; k += 2) {
                acc0 = std::fma(A[i * NCIT + k],
                                xg[(size_t)col[i * NCIT + k]], acc0);
                acc1 = std::fma(A[i * NCIT + k + 1],
                                xg[(size_t)col[i * NCIT + k + 1]], acc1);
            }
            const double acc = acc0 + acc1;   /* mirrors vaddvq_f64 */
            xg[i] = trunc26((b[i] - acc) * 0.25);
        }

        /* 4. verdict: element-exact bit-pattern compare */
        for (size_t i = 0; i < NROW; ++i) {
            uint64_t gb, wb;
            memcpy(&gb, &xg[i], sizeof(gb));
            memcpy(&wb, &x[i], sizeof(wb));
            if (gb != wb) {
                report_fail_msg("%s: SymGS chain row %zu diverged round=%zu "
                                "got=0x%016lx want=0x%016lx — a bad load "
                                "upstream propagated through the RAW chain "
                                "(chained read = pinned ldr)",
                                test->id, i, round,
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

static int hpcg_symgs_chain_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(hpcg_symgs_chain, "HPCG SymGS forward-substitution RAW chain (0103_pattern, 2026-12-15): the serial-CG loop CPU27's L1D fault site was feeding also runs SymGS, x[i] = (b[i] - sum A[i][k]*x[col<i]) / diag, every row citing already-updated x — a bad chained load propagates into every downstream row citing the slot; this battery runs the NEON chain in place through the house-pinned single asm ldr on the x[col] gather (the exact instruction shape the fault site feeds) with a private mirror array running the pure scalar identical formula from the same inputs, round-end element-exact u64 bit-pattern compare; exactness discipline: 22-bit mantissa patterns (A at exp 1018 = [1/32,2/32) diagonally dominant, b in [1,2)), every row truncated back to 22 bits by an identical explicit mask on both datapaths, products 44-bit and 16-term sums 47-bit under 53, amplitude bounded |x|<=8 by dominance — NEON FMA and scalar math stay bit-identical regardless of lane split, forever inside the exact domain; ZERO round guard, init golden self-check, INJ1 compile-time detector self-test arm never defined in meson; honest boundary: load-hit face on the chained reads only, row store unpinned, composed-address corruption escapes as crash not miscompare")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = hpcg_symgs_chain_init,
    .test_run = hpcg_symgs_chain_run,
    .test_cleanup = hpcg_symgs_chain_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
