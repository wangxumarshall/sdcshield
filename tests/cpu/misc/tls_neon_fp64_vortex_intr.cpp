/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_fp64_vortex_intr
 * @parblock
 * TLS C++-built (compiler-encoded) NEON FP64 vortex sentinel (2026-12-02,
 * user directive: load windows in C++, no fixed inline-assembly windows,
 * no fixed registers).
 *
 * Intrinsics twin of tls_neon_fp64_vortex (same panic lineage and
 * dual-face recipe, see that test's header): the six-SIGSEGV crash point
 * (RIP sdcshield+0xf7480 = AES RNG generateM128, CPU 31, ldr w1,
 * [tpidr_el0+off]) was COMPILER-GENERATED code, so this twin lets the
 * compiler generate the TLS access itself — the run loop references the
 * 16B-aligned __thread array elements DIRECTLY (never through a hoisted
 * pointer, which would degrade the TLS access to plain pointer
 * arithmetic), so GCC emits its natural tpidr-based TLS sequence
 * (recorded as an observation at verification). ZERO hand-written
 * window instructions, ZERO pinned registers; per the house 2026-11-25
 * paradigm note (ldp_stp_cpy_p08_intr) this is the field-relevant arm
 * of the encoding-discrimination pair.
 *
 * Both detection faces of the FP64 recipe
 * (memcpy_l2_cache_size_neon_fp64 house lineage):
 *   1. LSU face: a fresh 32-byte block of FINITE FP64 doubles stored
 *      into the __thread slot, immediately read back; stage-1 byte-exact
 *      compare against the independent golden (ZERO / STALE / GARBAGE).
 *   2. FP64-ALU face: the values that ACTUALLY came back through the
 *      NEON FP64 chain y = fma(x, x + 1.5, x * 0.5)
 *      [vaddq_f64/vmulq_f64/vfmaq_f64], compared byte-exact against a
 *      scalar volatile std::fma golden. Stage 1 passed but stage 2
 *      mismatches = corruption on the FP64 compute face; both stages
 *      consume the live read-back data, so a swap on EITHER the
 *      load-return path or the FP64 ALU datapath is caught and
 *      attributed.
 *
 * One compiler hazard needs the house-sanctioned single empty asm line
 * (anti-forwarding pin, the anti-DCE pin class of ldp_stp_cpy_p08_intr):
 * the C++ store into the TLS slot and the immediate read-back hit the
 * SAME block, which plain C++ lets the compiler forward at compile time
 * (eliding the loads under test). ONE `asm volatile ("" ::: "memory")`
 * — zero instructions, zero registers — forces a real store and real
 * loads. No other asm exists in this file.
 *
 * Data plane honesty (inherited): finite_fp64_from_random — exponent
 * pinned into [1023-8, 1023+8] so x+1.5 / x*0.5 / fma all stay finite;
 * payload entropy lower than the pure-random twin's in the exponent
 * field (the price of a bit-exact FP64 golden). Init runs a per-host
 * methodology self-check that FAILS the test on disagreement.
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

/* 16B-aligned; referenced DIRECTLY inside the run loop (never through a
 * hoisted pointer) so the compiler emits its natural TLS addressing */
static __thread uint64_t tls_neon[TLS_QWORDS] __attribute__((aligned(16)));

#if defined(__aarch64__)
namespace {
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

        /* the ONE empty asm line (house anti-forwarding pin class): zero
         * instructions, zero registers — pure compiler fence so the
         * read-back below cannot be compile-time-forwarded. */
        asm volatile ("" ::: "memory");

        /* C++-built read-back: DIRECT __thread array references — the
         * compiler generates the TLS addressing (its natural encoding) */
        const uint64x2_t r0 = vld1q_u64(&tls_neon[0]);
        const uint64x2_t r1 = vld1q_u64(&tls_neon[2]);

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[2] = { r0, r1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: C++-built TLS NEON FP64 block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: C++-built TLS NEON FP64 block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: C++-built TLS NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-built "
                                    "crash-point TLS load)",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face: the ACTUAL read-back values through the
         * NEON fma chain vs the scalar golden */
        for (size_t p = 0; p < 2; ++p) {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(rb[p]));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[p * 2 + j]) {
                    report_fail_msg("%s: C++-built FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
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

DECLARE_TEST(tls_neon_fp64_vortex_intr, "C++-built (compiler-encoded) TLS NEON FP64 vortex (intrinsics twin of tls_neon_fp64_vortex, house 2026-11-25 paradigm: the six-SIGSEGV crash point was compiler-generated code): the 16B-aligned __thread block referenced DIRECTLY in the loop so GCC emits its natural tpidr-based TLS addressing, a 32-byte FINITE-FP64 block stored and immediately read back over the compiler-chosen NEON encoding — ZERO hand-written window instructions and ZERO pinned registers (one empty asm compiler-fence line, zero instructions, keeps the read-back loads from being compile-time-forwarded) — with BOTH detection faces: stage-1 LSU byte-exact compare (ZERO/STALE/GARBAGE) and stage-2 FP64-ALU compare of the fma chain y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden; the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_fp64_vortex_intr_init,
    .test_run = tls_neon_fp64_vortex_intr_run,
    .test_cleanup = tls_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
