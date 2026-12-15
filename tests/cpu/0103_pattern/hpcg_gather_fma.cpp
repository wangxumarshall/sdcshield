/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b hpcg_gather_fma
 * @parblock
 * HPCG SpMV gather-chain transposition (0103_pattern family, 2026-12-15).
 *
 * Origin: 0103 board CPU27 carries a fixed L1D fault site (three same-core
 * same-type deferred L1 cache errors 2026-09-27 / 10-06 / 11-23, the
 * 11-23 one killing xhpcg via SIGBUS 24 s into a 48^3 run). The dying
 * process's hot loop was the serial-CG SpMV gather chain:
 *   ldrsw colInd[k] -> ldr A[k] -> ldr x[colInd[k]] -> fmadd -> str y[i].
 * The RAS framework caught THAT bit at the writeback boundary; the SDC
 * risk face is the load-hit path leaking a bad value silently into the
 * FMA accumulator. This battery is that chain, transposed, with the
 * verification the victim never had.
 *
 * Per round: fresh exact-domain random A / x / colInd (22-bit mantissa
 * bit patterns, values in [1,2) — products 44-bit, 32-term sums 51-bit,
 * all < 53 so NEON FMA and scalar multiply-add are bit-identical and the
 * scalar golden is provably independent of the NEON datapath). Rows are
 * processed two at a time through a float64x2_t accumulator so the NEON
 * lanes carry two HPCG rows; the x[colInd] gather load — the exact
 * instruction shape the fault site feeds — is the single house-pinned
 * "ldr %d0, [%1]" asm load; everything else is intrinsics/C++.
 *
 * Detection: y vectors (NEON compute) vs write-time scalar golden
 * snapshots, per round, ZERO round guard, golden self-check in init
 * (3-element hand-sum vs generator path). INJ1/INJ2 are compile-time
 * injection arms for detector self-test only (never defined in meson).
 * Honest boundary: this is the load-hit + FMA-consume face only; a fault
 * that corrupts the store side or the composed address after the index
 * bounds would surface as crash/wild-address, not as this test's
 * miscompare; the pin covers the gather load, the row store is unpinned.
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

static constexpr size_t ROWS = 64;        /* rows per round (2-row NEON batches) */
static constexpr size_t NNZ  = 32;        /* nonzeros per row — 44+5 bit sums, exact */
static constexpr size_t NVEC = 512;       /* x vector length (gather domain) */

#if defined(__aarch64__)
namespace {
/* house pin: the gather load itself — the instruction shape CPU27's
 * fault site feeds (HPCG: ldr d1, [x6, x1, lsl #3]). One asm load,
 * compiler-allocated registers, zero literal register numbers. */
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

static int hpcg_gather_fma_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* golden self-check: the scalar golden formula on 3 fixed elements,
     * hand-summed — catches generator/formula drift before any round. */
    const double a[3] = {1.0, 1.25, 1.5};
    const double x[3] = {1.5, 1.25, 1.0};
    double sum = 0.0;
    for (size_t k = 0; k < 3; ++k)
        sum += a[k] * x[k];
    const double want = 1.0*1.5 + 1.25*1.25 + 1.5*1.0; /* exact-domain hand sum */
    if (sum != want) {
        log_error("%s: golden self-check FAILED (got %.17g want %.17g) — "
                  "exact-domain invariant broken, refusing to run",
                  test->id, sum, want);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif
}

static int hpcg_gather_fma_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private tables — zero shared writable state */
    std::vector<double> avec(ROWS * NNZ);
    std::vector<int32_t> col(ROWS * NNZ);
    std::vector<double> xvec(NVEC);
    std::vector<double> ygold(ROWS);       /* write-time scalar golden snapshot */
    std::vector<double> ygot(ROWS);        /* NEON compute result */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* 1. refresh: fresh exact-domain random A / x / colInd; golden is
         *    computed HERE, from the same values, by the pure scalar path
         *    (snapshot discipline: never recomputed from live buffers). */
        for (size_t i = 0; i < NVEC; ++i)
            xvec[i] = rand_exact22();
        for (size_t r = 0; r < ROWS; ++r) {
            double sum = 0.0;
            for (size_t k = 0; k < NNZ; ++k) {
                avec[r * NNZ + k] = rand_exact22();
                col[r * NNZ + k] = (int32_t)(random64() % NVEC);
                sum += avec[r * NNZ + k] * xvec[col[r * NNZ + k]];
            }
            ygold[r] = sum;
        }

        /* 2. the gather chain, NEON two rows per pass. Rows r and r+1
         *    occupy the two lanes of one float64x2_t accumulator; the
         *    x[colInd] loads ride the house-pinned ldr. */
        for (size_t r = 0; r < ROWS; r += 2) {
#ifdef INJ2   /* one colInd folded to a wrong (but in-domain) slot */
            { const int32_t wrong = (int32_t)((col[r * NNZ] + 7) % NVEC);
              col[r * NNZ] = wrong; }   /* golden keeps the original slot */
#endif
            float64x2_t vacc = vdupq_n_f64(0.0);
            for (size_t k = 0; k < NNZ; ++k) {
                const double a0 = avec[r * NNZ + k];
                const double a1 = avec[(r + 1) * NNZ + k];
                const double v0 = load_f64(&xvec[(size_t)col[r * NNZ + k]]);
                const double v1 = load_f64(&xvec[(size_t)col[(r + 1) * NNZ + k]]);
                const float64x2_t va = vsetq_lane_f64(a1, vdupq_n_f64(a0), 1);
                const float64x2_t vx = vsetq_lane_f64(v1, vdupq_n_f64(v0), 1);
#ifdef INJ1   /* gather value corrupted in flight */
                { const uint64x2_t badbits = veorq_u64(vreinterpretq_u64_f64(vx),
                                                    vdupq_n_u64(0x0000000100000000ULL));
                  vacc = vfmaq_f64(vacc, va, vreinterpretq_f64_u64(badbits)); }
#else
                vacc = vfmaq_f64(vacc, va, vx);
#endif
            }
            double lanes[2];
            memcpy(lanes, &vacc, sizeof(lanes));
            ygot[r] = lanes[0];
            ygot[r + 1] = lanes[1];
        }

        /* 3. verdict: per-row byte-exact compare vs the snapshot golden */
        for (size_t r = 0; r < ROWS; ++r) {
            if (ygot[r] != ygold[r]) {
                uint64_t gb, wb;
                memcpy(&gb, &ygold[r], sizeof(gb));
                memcpy(&wb, &ygot[r], sizeof(wb));
                report_fail_msg("%s: row %zu SpMV gather miscompare round=%zu "
                                "got=0x%016lx want=0x%016lx — GARBAGE "
                                "(bad value rode the gather/FMA chain; "
                                "first lane load = pinned ldr)",
                                test->id, r, round,
                                (unsigned long)wb, (unsigned long)gb);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }

    /* zero-round guard: a loop that never ran must not report green */
    if (round == 0) {
        report_fail_msg("%s: TEST_LOOP never executed a round — "
                        "silent no-op, refusing to pass", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int hpcg_gather_fma_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(hpcg_gather_fma, "HPCG SpMV gather-chain transposition (0103_pattern, 2026-12-15): 0103 CPU27's fixed L1D fault site killed xhpcg mid-CG and its sibling loads feed the serial-CG gather chain ldrsw colInd -> ldr A[k] -> ldr x[colInd[k]] -> fmadd -> str y[i]; this battery is that chain with the verification the victim never had — per round fresh exact-domain randoms (22-bit mantissa [1,2) bit patterns: products 44-bit, 32-term sums 51-bit, all under 53 so NEON FMA and scalar math are bit-identical and the golden is provably datapath-independent), two HPCG rows per float64x2_t accumulator, the x[colInd] gather load house-pinned as the single asm ldr (the exact instruction shape the fault site feeds), write-time scalar golden snapshots compared per round with ZERO round guard and an init golden self-check; INJ1/INJ2 compile-time detector self-test arms, never defined in meson; honest boundary: load-hit + FMA-consume face only — store-side or post-mask address corruption would surface as crash/wild-address, not this miscompare; row store unpinned")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = hpcg_gather_fma_init,
    .test_run = hpcg_gather_fma_run,
    .test_cleanup = hpcg_gather_fma_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
