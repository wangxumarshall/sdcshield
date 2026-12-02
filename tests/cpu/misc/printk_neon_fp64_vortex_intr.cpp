/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_fp64_vortex_intr
 * @parblock
 * printk-shaped C++-built (compiler-encoded) NEON FP64 vortex sentinel
 * (2026-12-02, user directive: load windows in C++, no fixed
 * inline-assembly windows, no fixed registers).
 *
 * Intrinsics twin of printk_neon_fp64_vortex (same panic lineage and
 * dual-face recipe, see that test's header): the vprintk_emit+0x2d8
 * five-register corpse shape expressed as PLAIN C++ (vld1q_u64 /
 * vst1q_u64 — ZERO hand-written window instructions, ZERO pinned
 * registers, compiler free to encode; per the house 2026-11-25 paradigm
 * note in ldp_stp_cpy_p08_intr, compiler-generated code is the
 * field-relevant SDC face — this is the field arm of the
 * encoding-discrimination pair) with BOTH detection faces of the FP64
 * recipe (memcpy_l2_cache_size_neon_fp64 house lineage):
 *
 *   1. LSU face: five 16-byte vectors of FINITE FP64 doubles loaded in
 *      parallel, stored as a masked-ring vst1q burst, immediately read
 *      back; stage-1 byte-exact compare against the independent golden
 *      (ZERO / STALE / GARBAGE triage unchanged).
 *   2. FP64-ALU face: the values that ACTUALLY came back are fed
 *      through the NEON FP64 chain
 *          y = fma(x, x + 1.5, x * 0.5)    [vaddq_f64/vmulq_f64/vfmaq_f64]
 *      and compared byte-exact against a scalar volatile std::fma
 *      golden. Stage 1 passed but stage 2 mismatches = corruption on
 *      the FP64 compute face; both stages consume the live read-back
 *      data, so a swap on EITHER the load-return path or the FP64 ALU
 *      datapath is caught and attributed.
 *
 * One compiler hazard needs the house-sanctioned single empty asm line
 * (anti-forwarding pin, the anti-DCE pin class of ldp_stp_cpy_p08_intr):
 * the store burst and the immediate read-back hit the SAME ring slot,
 * which plain C++ lets the compiler forward at compile time (eliding
 * the loads under test). ONE `asm volatile ("" ::: "memory")` — zero
 * instructions, zero registers — forces real stores and real loads. No
 * other asm exists in this file.
 *
 * Data plane honesty (inherited): finite_fp64_from_random (exponent
 * pinned into [1023-8, 1023+8] so x+1.5 / x*0.5 / fma all stay finite,
 * mantissas full-52-bit-random or high-Hamming alternating) — payload
 * entropy is LOWER than the pure-random twin's in the exponent field;
 * that is the price of a bit-exact FP64 golden. All comparisons
 * bit-exact on finite values. Init runs a per-host methodology
 * self-check (NEON chain vs scalar golden) that FAILS the test on
 * disagreement.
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

static constexpr size_t NBLOCK = 5;                  /* five-register corpse shape (x9..x13), widened to q */
static constexpr size_t QWORDS  = NBLOCK * 2;        /* 5 x 16B = 80B = 10 FP64 golden slots */
static constexpr size_t RING_BYTES = 64 * 1024;      /* L1-resident private ring (corpse log-buffer geometry) */
static constexpr size_t RING_MASK  = RING_BYTES - 1; /* masked AND wrap (the corpse x5 shape) */
static constexpr size_t KEEP_ROUNDS = 8;              /* stale-triage history depth */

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
    const uint64_t kHighHamming[2] = { 0x40AAAAAAAAAAAAAULL, 0x4055555555555555ULL };
    for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); ++i) {
        const double lanes[2] = { plain[i], plain[i] };
        const float64x2_t y = neon_fma_v2(vld1q_f64(lanes));
        double out[2];
        vst1q_f64(out, y);
        if (out[0] != scalar_reference(plain[i]) || out[1] != out[0]) {
            log_warning("printk_neon_fp64_vortex_intr: FP64 self-check mismatch x=%g",
                        plain[i]);
            return false;
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        const double x = double_of_bits(kHighHamming[i]);
        const double lanes[2] = { x, x };
        const float64x2_t y = neon_fma_v2(vld1q_f64(lanes));
        double out[2];
        vst1q_f64(out, y);
        if (out[0] != scalar_reference(x) || out[1] != scalar_reference(x)) {
            log_warning("printk_neon_fp64_vortex_intr: FP64 self-check mismatch "
                        "high-Hamming x=0x%016lx",
                        (unsigned long)kHighHamming[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int printk_neon_fp64_vortex_intr_init(struct test *test)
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

static int printk_neon_fp64_vortex_intr_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* +128B padding beyond the wrap window: w may reach RING_MASK-8 and the
     * 80B store burst spans [w, w+80] — the pad keeps every burst in-allocation */
    std::vector<uint64_t> ring(RING_BYTES / 8 + 16, 0xA5A5A5A5A5A5A5A5ULL);
    std::vector<uint64_t> golden(QWORDS);                  /* FP64 x cargo (bits) */
    std::vector<uint64_t> golden_y(QWORDS);                /* scalar fma golden (bits) */
    std::vector<uint64_t> history(KEEP_ROUNDS * QWORDS);   /* stale-triage: x blocks of the last rounds */
    uint64_t *rp = ring.data();
    uint64_t wptr = random64() & RING_MASK & ~7ULL;        /* random phase, 8B-aligned */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 80B finite-FP64 "message" + scalar fma golden */
        for (size_t s = 0; s < QWORDS; ++s) {
            const double x = finite_fp64_from_random(random64());
            std::memcpy(&golden[s], &x, 8);
            const double y = scalar_reference(x);
            std::memcpy(&golden_y[s], &y, 8);
        }

        uint64_t w = wptr;
        w = (w + 8) & RING_MASK;                          /* advance + mask wrap; stays 8B-aligned */
        w &= ~7ULL;
        wptr = w;
        uint64_t *slot = rp + (w / 8);
        const uint64_t *g = golden.data();

        /* C++-built five-vector window: compiler-chosen encodings for the
         * parallel block load, the masked-ring store burst, and the
         * back-to-back read-back. No pinned instructions, no pinned
         * registers. */
        const uint64x2_t v0 = vld1q_u64(g + 0);
        const uint64x2_t v1 = vld1q_u64(g + 2);
        const uint64x2_t v2 = vld1q_u64(g + 4);
        const uint64x2_t v3 = vld1q_u64(g + 6);
        const uint64x2_t v4 = vld1q_u64(g + 8);
        vst1q_u64(slot + 0, v0);
        vst1q_u64(slot + 2, v1);
        vst1q_u64(slot + 4, v2);
        vst1q_u64(slot + 6, v3);
        vst1q_u64(slot + 8, v4);

        /* the ONE empty asm line (house anti-forwarding pin class): zero
         * instructions, zero registers — pure compiler fence so the
         * read-back below cannot be compile-time-forwarded. */
        asm volatile ("" ::: "memory");

        const uint64x2_t r0 = vld1q_u64(slot + 0);
        const uint64x2_t r1 = vld1q_u64(slot + 2);
        const uint64x2_t r2 = vld1q_u64(slot + 4);
        const uint64x2_t r3 = vld1q_u64(slot + 6);
        const uint64x2_t r4 = vld1q_u64(slot + 8);

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[5] = { r0, r1, r2, r3, r4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: C++-built NEON FP64 block miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, round, s);
                } else {
                    /* stale hunt: match the read-back against the golden slots
                     * of the last KEEP_ROUNDS rounds. */
                    long stale_round = -1; size_t stale_slot = 0;
                    for (size_t r = 0; r < KEEP_ROUNDS && r < round && stale_round < 0; ++r) {
                        size_t hr = (round + KEEP_ROUNDS - 1 - r) % KEEP_ROUNDS;
                        for (size_t t = 0; t < QWORDS; ++t) {
                            if (got == history[hr * QWORDS + t]) {
                                stale_round = (long)(round - 1 - r);
                                stale_slot = t;
                                break;
                            }
                        }
                    }
                    if (stale_round >= 0)
                        report_fail_msg("%s: C++-built NEON FP64 block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: C++-built NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-built "
                                        "NEON load path)",
                                        test->id, round, s, (unsigned long)got,
                                        (unsigned long)golden[s]);
                }
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face: the ACTUAL read-back values through the
         * NEON fma chain vs the scalar golden; stage 1 just matched the x's,
         * so a mismatch here sits on the FP64 compute face */
        for (size_t p = 0; p < NBLOCK; ++p) {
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

        /* commit this round's golden x into the history ring for future stale hunts */
        memcpy(&history[(round % KEEP_ROUNDS) * QWORDS], golden.data(), sizeof(golden));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int printk_neon_fp64_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_neon_fp64_vortex_intr, "C++-built (compiler-encoded) printk-shaped NEON FP64 vortex (intrinsics twin of printk_neon_fp64_vortex, house 2026-11-25 paradigm): five vld1q_u64 16-byte FINITE-FP64 vectors loaded in parallel, stored as a masked-ring vst1q burst, immediately read back — ZERO hand-written window instructions and ZERO pinned registers (one empty asm compiler-fence line, zero instructions, keeps the read-back loads from being compile-time-forwarded) — with BOTH detection faces: stage-1 LSU byte-exact compare (ZERO/STALE/GARBAGE) and stage-2 FP64-ALU compare of the fma chain y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden; the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_fp64_vortex_intr_init,
    .test_run = printk_neon_fp64_vortex_intr_run,
    .test_cleanup = printk_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
