/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_fp64_vortex_intr
 * @parblock
 * TLS NEON FP64 vortex sentinel, rowmajor-family load encoding
 * (2026-12-02, user directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics
 * twin of tls_neon_fp64_vortex (one empty asm compiler fence); after
 * the full 6x1h zero-hit soak (run-logs/
 * intr_vortex_6x1h_20261202-1513) the user's escalation directive
 * converted the window to the rowmajor family style — "pin the
 * instruction form, free the registers" (the neon_rot_ldr_at_top
 * lineage that HIT this machine 2026-11-01, ttf 8.9s; the 0102
 * fp64_dump champion). Every window load is now the house load_vec
 * pin:
 *
 *     asm volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory")
 *
 * — single-LDR form pinned, q register compiler-allocated ("=w"),
 * zero literal register numbers. The compiler fence is GONE
 * (asm-volatile opacity). The crash-point ADDRESSING stays
 * compiler-natural: direct __thread array references materialize
 * the tpidr-based address, the asm loads through that register —
 * the six-SIGSEGV crash-point access class survives the conversion.
 *
 * Rowmicroarchitecture context grafted per the user's directive:
 *   - dead load at the top of every round (scratch buffer, result
 *     unused, asm-pinned against DCE);
 *   - rotating ALU: superseded by the EXISTING FP64 compute face —
 *     stage 2 already runs the read-back through
 *     vaddq_f64/vmulq_f64/vfmaq_f64 against a scalar volatile
 *     std::fma golden; kept verbatim;
 *   - back-to-back double store of the stage-2 results (temp +
 *     results buffers, store density; hot compare in-register);
 *   - alternating sweep order: NOT APPLICABLE — the TLS block is a
 *     single 32-byte unit (stated honestly).
 *
 * Both detection faces are unchanged from the FP64 recipe
 * (memcpy_l2_cache_size_neon_fp64 house lineage):
 *   1. LSU face: stage-1 byte-exact golden compare (ZERO / STALE /
 *      GARBAGE triage);
 *   2. FP64-ALU face: stage-2 fma chain on the ACTUAL read-back,
 *      scalar golden, FP64-ALU triage arm.
 *
 * Data plane honesty (inherited): finite_fp64_from_random — exponent
 * pinned into [1023-8, 1023+8]; payload entropy lower than the
 * pure-random twin's in the exponent field (the price of a bit-exact
 * FP64 golden). Init runs a per-host methodology self-check that
 * FAILS the test on disagreement.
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

static constexpr size_t TLS_QWORDS = 4;   /* 32B = one NEON q pair (2 x 128-bit) = 4 FP64 lanes */
static constexpr size_t SCRATCH_VECS = 8; /* dead-load target (power of two) */

/* 16B-aligned; referenced DIRECTLY inside the run loop so the compiler
 * materializes the tpidr-based TLS address naturally */
static __thread uint64_t tls_neon[TLS_QWORDS] __attribute__((aligned(16)));

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pin: single-LDR form pinned, register free */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

constexpr double kC1 = 1.5;
constexpr double kC2 = 0.5;

constexpr uint64_t kMantissaAlternatingA = 0x000AAAAAAAAAAAAAULL;
constexpr uint64_t kMantissaAlternating5 = 0x0005555555555555ULL;

static inline double double_of_bits(uint64_t bits)
{
    double value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static double finite_fp64_from_random(uint64_t random)
{
    /* Exponent in [1023-8, 1023+8] keeps x+1.5 / x*0.5 / fma finite;
     * never zero/NaN/Inf by construction */
    const uint64_t sign = random & 0x8000000000000000ULL;
    const uint64_t exponent = (1023ULL - 8ULL + ((random >> 1) % 17ULL)) << 52;
    uint64_t mantissa;
    if (random & 0x100ULL)
        mantissa = kMantissaAlternatingA;
    else if (random & 0x200ULL)
        mantissa = kMantissaAlternating5;
    else
        mantissa = (random >> 12) & 0x000FFFFFFFFFFFFFULL;
    return double_of_bits(sign | exponent | mantissa);
}

static double scalar_reference(double x)
{
    volatile double input = x;
    volatile double t = input + kC1;
    volatile double u = input * kC2;
    return std::fma(input, t, u);
}

static inline float64x2_t neon_fma_v2(float64x2_t x)
{
    const float64x2_t c1 = vdupq_n_f64(kC1);
    const float64x2_t c2 = vdupq_n_f64(kC2);
    return vfmaq_f64(vmulq_f64(x, c2), x, vaddq_f64(x, c1));
}

static bool fp64_self_check()
{
    const double plain[] = { 0.0, 1.0, -2.5, 1024.25,
                             -0.000244140625, 3.75, -65536.5 };
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); ++i) {
        const double lanes[2] = { plain[i], plain[i] };
        const float64x2_t y = neon_fma_v2(vld1q_f64(lanes));
        double out[2];
        vst1q_f64(out, y);
        if (out[0] != scalar_reference(plain[i]) || out[1] != out[0]) {
            log_warning("tls_neon_fp64_vortex_intr: FP64 self-check mismatch x=%g",
                        plain[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int tls_neon_fp64_vortex_intr_init(struct test *test)
{
#if defined(__aarch64__)
    if (!fp64_self_check())
        return EXIT_FAILURE;
    (void)test;
    return EXIT_SUCCESS;
#else
    (void)test;
    return EXIT_SKIP;
#endif
}

static int tls_neon_fp64_vortex_intr_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    std::vector<uint64_t> golden(TLS_QWORDS);    /* FP64 x cargo (bits) */
    std::vector<uint64_t> golden_y(TLS_QWORDS);  /* scalar fma golden (bits) */
    std::vector<uint64_t> prev(TLS_QWORDS);      /* previous round's x block — stale triage */
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(TLS_QWORDS);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(TLS_QWORDS);  /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 32B finite-FP64 block: write the TLS block + independent
         * golden x/y + keep last round's x block for stale triage */
        uint64_t cur[TLS_QWORDS];
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            const double x = finite_fp64_from_random(random64());
            std::memcpy(&cur[s], &x, 8);
            const double y = scalar_reference(x);
            std::memcpy(&golden_y[s], &y, 8);
        }
        memcpy(tls_neon, cur, sizeof(cur));
        memcpy(golden.data(), cur, sizeof(cur));

        /* rowmajor signature: dead load at the top — result unused, asm-pinned */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* pinned read-back: DIRECT __thread array references keep the
         * compiler-natural tpidr-based address computation */
        const uint64x2_t r0 = load_vec(&tls_neon[0]);
        const uint64x2_t r1 = load_vec(&tls_neon[2]);

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[2] = { r0, r1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: pinned-load TLS NEON FP64 block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: pinned-load TLS NEON FP64 block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: pinned-load TLS NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-addressed "
                                    "crash-point TLS load)",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face (unchanged recipe): the ACTUAL read-back
         * through the NEON fma chain vs the scalar golden; results
         * double-stored back-to-back (temp + results) */
        for (size_t p = 0; p < 2; ++p) {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(rb[p]));
            vst1q_u64(&temp[p * 2], vreinterpretq_u64_f64(y));
            vst1q_u64(&results[p * 2], vreinterpretq_u64_f64(y));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[p * 2 + j]) {
                    report_fail_msg("%s: pinned-load FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
                                    "golden — corruption on the FP64 compute face vaddq/vmulq/vfmaq) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, p * 2 + j,
                                    (unsigned long)got[j],
                                    (unsigned long)golden_y[p * 2 + j]);
                    return EXIT_FAILURE;
                }
            }
        }

        memcpy(prev.data(), cur, sizeof(cur));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int tls_neon_fp64_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_neon_fp64_vortex_intr, "TLS NEON FP64 vortex, rowmajor-family pinned-load encoding (converted 2026-12-02 after the pure-intrinsics window soaked 6x1h zero-hit): the six-SIGSEGV crash-point TLS access kept compiler-addressed (direct __thread references, natural tpidr-based address) with the LOAD pinned as the house single-LDR form (q register compiler-allocated, zero literal register numbers), dead load at loop top (asm anti-DCE), back-to-back double store of stage-2 results; both faces unchanged — stage-1 LSU byte-exact golden compare (ZERO/STALE/GARBAGE) and stage-2 FP64-ALU fma chain on the ACTUAL read-back against a scalar volatile std::fma golden; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_fp64_vortex_intr_init,
    .test_run = tls_neon_fp64_vortex_intr_run,
    .test_cleanup = tls_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
