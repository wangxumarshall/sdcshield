/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_fp64_vortex
 * @parblock
 * TLS NEON FP64 vortex sentinel (2026-12-02).
 *
 * NEON+FP64 extension of tls_neon_vortex (same panic lineage, see that
 * test's header): the machine's only repeatedly-reproduced crash point —
 * six user-space SIGSEGVs (2026-10-29/30) all at RIP sdcshield+0xf7480 =
 * AES RNG generateM128, all on CPU 31, all in
 *
 *     ldr w1, [tpidr_el0 + off]   // read TLS thread_num
 *
 * — with the in-flight return corrupted while memory held the right
 * value. This extension keeps the crash-point addressing (asm-pinned
 * mrs tpidr_el0 with the base being the mrs result itself, register-
 * offset ldr q x2) and adds the FP64 faces per the house recipe of
 * memcpy_l2_cache_size_neon_fp64:
 *
 *   1. LSU face (asm window identical to the NEON twin): C++ stores a
 *      fresh 32-byte block of FINITE FP64 doubles into the 16B-aligned
 *      __thread slot, asm immediately reloads it back-to-back
 *      (mrs x0, tpidr_el0 ; ldr q,[x0,off] ; ldr q,[x0,off+16]);
 *      stage-1 byte-exact compare against the independent golden
 *      (ZERO / STALE / GARBAGE triage unchanged).
 *   2. FP64-ALU face (new detection surface): the values that ACTUALLY
 *      came back are fed through the NEON FP64 chain
 *          y = fma(x, x + 1.5, x * 0.5)      [vaddq_f64/vmulq_f64/vfmaq_f64]
 *      and compared byte-exact against a scalar volatile std::fma golden.
 *      Stage 1 passed but stage 2 mismatches = corruption on the FP64
 *      compute face; both stages consume the live read-back data, so a
 *      swap on EITHER the load-return path or the FP64 ALU datapath is
 *      caught and attributed.
 *
 * Data plane honesty: finite_fp64_from_random (exponent pinned into
 * [1023-8, 1023+8] so x+1.5 / x*0.5 / fma all stay finite, mantissas
 * full-52-bit-random or high-Hamming alternating) — payload entropy is
 * LOWER than the pure-random twin's in the exponent field; that is the
 * price of a bit-exact FP64 golden. All comparisons bit-exact on finite
 * values. Init runs a per-host methodology self-check (NEON chain vs
 * scalar golden) that FAILS the test on disagreement.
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

/* 16B-aligned so the NEON loads are naturally aligned (function is
 * alignment-agnostic on this kernel — SCTLR A=0 — but the crash-point
 * shape deserves the canonical geometry) */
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
            log_warning("tls_neon_fp64_vortex: FP64 self-check mismatch x=%g",
                        plain[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int tls_neon_fp64_vortex_init(struct test *test)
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

static int tls_neon_fp64_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    std::vector<uint64_t> golden(TLS_QWORDS);    /* FP64 x cargo (bits) */
    std::vector<uint64_t> golden_y(TLS_QWORDS);  /* scalar fma golden (bits) */
    std::vector<uint64_t> prev(TLS_QWORDS);      /* previous round's x block — stale triage */
    uint64_t *tp_slot = &tls_neon[0];

    /* the __thread block's offset from tpidr_el0 is link-time constant per TU;
     * compute it at run entry from the same compiler builtin the asm register
     * mirrors, and hand it to asm as an operand */
    uint64_t tp = (uint64_t)__builtin_thread_pointer();
    uint64_t tls_off = (uint64_t)((uintptr_t)tp_slot - (uintptr_t)tp);

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 32B finite-FP64 block: write TLS + independent golden x/y
         * + keep last round's x block for stale triage */
        uint64_t cur[TLS_QWORDS];
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            const double x = finite_fp64_from_random(random64());
            std::memcpy(&cur[s], &x, 8);
            const double y = scalar_reference(x);
            std::memcpy(&golden_y[s], &y, 8);
        }
        memcpy(tp_slot, cur, sizeof(cur));
        memcpy(golden.data(), cur, sizeof(cur));

        uint64x2_t v0, v1;
        asm volatile(
            /* crash-point instruction pair (six corpse confirmations), base
             * = the mrs result itself — the crash-point datapath, not a
             * separately-passed register — carrying FP64 cargo.
             * Two LDR (register-offset) loads: LDP has no register-offset
             * addressing form, and the crash point is a single LDR shape */
            "mrs  x0, tpidr_el0\n\t"
            "ldr  %q[a], [x0, %[off]]\n\t"
            "ldr  %q[b], [x0, %[off2]]\n\t"
            : [a] "=w"(v0), [b] "=w"(v1)
            : [tp] "r"(tp), [off] "r"(tls_off), [off2] "r"(tls_off + 16)
            : "x0", "memory");

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[2] = { v0, v1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: TLS NEON FP64 block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: TLS NEON FP64 block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: TLS NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the crash-point "
                                    "NEON load mrs tpidr_el0 + ldr q,[x0,off])",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face: the ACTUAL read-back values through the
         * NEON fma chain vs the scalar golden; stage 1 just matched the x's,
         * so a mismatch here sits on the FP64 compute face */
        for (size_t p = 0; p < 2; ++p) {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(rb[p]));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[p * 2 + j]) {
                    report_fail_msg("%s: FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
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

static int tls_neon_fp64_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_neon_fp64_vortex, "TLS NEON FP64 vortex (NEON+FP64 extension of tls_neon_vortex, house recipe of memcpy_l2_cache_size_neon_fp64): the six-SIGSEGV crash-point pair mrs tpidr_el0 + ldr q,[x0,off] x2 asm-pinned back-to-back with a C++ store, the TLS block carrying 32B of FINITE FP64 doubles — two detection faces: stage-1 LSU byte-exact compare vs the independent golden (ZERO/STALE/GARBAGE triage) and stage-2 FP64-ALU compare of the fma chain vaddq/vmulq/vfmaq y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden — load-return OR FP64-datapath corruption caught and attributed; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_fp64_vortex_init,
    .test_run = tls_neon_fp64_vortex_run,
    .test_cleanup = tls_neon_fp64_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
