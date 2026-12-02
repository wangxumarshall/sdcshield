/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_fp64_vortex
 * @parblock
 * printk-shaped NEON FP64 vortex sentinel (2026-12-02).
 *
 * NEON+FP64 extension of printk_neon_vortex (same panic lineage, see that
 * test's header): the 2026-10-29 vprintk_emit+0x2d8 corpse shape — five
 * parallel registers of an 80-byte block, stored as a masked-ring burst,
 * immediately read back — with the datapath now carrying FINITE FP64
 * doubles AND an FP64 compute consumption face, per the house recipe of
 * memcpy_l2_cache_size_neon_fp64:
 *
 *   1. LSU face (asm-pinned, identical window to the NEON twin):
 *      ldp q/ldp q/ldr q five-register load of 10 finite doubles ->
 *      add-composed ring pointer -> stp/stp/str burst into the 64KB
 *      masked ring -> immediate read-back; stage-1 byte-exact compare
 *      against the independent golden (ZERO / STALE / GARBAGE triage
 *      unchanged).
 *   2. FP64-ALU face (new detection surface): the values that ACTUALLY
 *      came back over the wire are fed through the NEON FP64 chain
 *          y = fma(x, x + 1.5, x * 0.5)      [vaddq_f64/vmulq_f64/vfmaq_f64]
 *      and compared byte-exact against a scalar volatile std::fma golden
 *      computed from the golden x's. Stage 1 passed but stage 2 mismatches
 *      = corruption on the FP64 compute face; both stages consume the
 *      live read-back data, so a swap on EITHER the load-return path or
 *      the FP64 ALU datapath is caught and attributed.
 *
 * Data plane honesty: the pure-random twins carry random64() bits (~half
 * would be NaN doubles — unusable for byte-exact compute verification);
 * this extension uses finite_fp64_from_random (exponent pinned into
 * [1023-8, 1023+8] so x+1.5 / x*0.5 / fma all stay finite, mantissas
 * full-52-bit-random or high-Hamming alternating). Payload entropy is
 * therefore LOWER than the pure-random twin's in the exponent field —
 * that is the price of a bit-exact FP64 golden; the LSU path still sees
 * high-toggling payloads. All comparisons are bit-exact memcmp on finite
 * values (NaN category logic not needed by construction).
 *
 * Init runs a per-host methodology self-check (NEON chain vs scalar
 * golden on fixed samples) — a host where the two disagree fails the
 * test at init rather than silently producing bogus goldens.
 *
 * Register-number fidelity note (inherited): the asm window pins the
 * INSTRUCTION shape; "=w" operands let the compiler allocate v-regs —
 * there is no NEON corpse on this machine to be literal about.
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

// 52-bit alternating high-Hamming mantissas (house recipe): the prefix
// keeps them inside the mantissa field when OR-ed with exponent/sign.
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
    // Exponent in [1023-8, 1023+8] keeps x+1.5 and x*0.5 (and the fma)
    // finite; half the mantissas are alternating high-Hamming patterns to
    // maximize FP64 datapath toggling. Never zero/NaN/Inf by construction.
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

// Deliberately scalar: volatile intermediates prevent GCC from contracting
// or vectorizing this onto the NEON FMA path the test is checking.
static double scalar_reference(double x)
{
    volatile double input = x;
    volatile double t = input + kC1;
    volatile double u = input * kC2;
    return std::fma(input, t, u);
}

// The NEON consumption chain: y = fma(x, x + kC1, x * kC2).
static inline float64x2_t neon_fma_v2(float64x2_t x)
{
    const float64x2_t c1 = vdupq_n_f64(kC1);
    const float64x2_t c2 = vdupq_n_f64(kC2);
    return vfmaq_f64(vmulq_f64(x, c2), x, vaddq_f64(x, c1));
}

// Per-host methodology self-check: the NEON chain and the scalar golden
// must agree bit-exactly on fixed finite samples before any round runs.
// Plain samples as decimal literals (exactly representable); two
// high-Hamming patterns from the house recipe as raw bits.
static bool fp64_self_check()
{
    const double plain[] = { 0.0, 1.0, -2.5, 1024.25,
                             -0.000244140625, 3.75, -65536.5 };
    const uint64_t kHighHamming[2] = { 0x40AAAAAAAAAAAAAULL, 0x4055555555555555ULL };
    constexpr size_t kPlain = sizeof(plain) / sizeof(plain[0]);

    for (size_t i = 0; i < kPlain; ++i) {
        const double lanes[2] = { plain[i], plain[i] };
        const float64x2_t y = neon_fma_v2(vld1q_f64(lanes));
        double out[2];
        vst1q_f64(out, y);
        const double ref = scalar_reference(plain[i]);
        uint64_t got, want;
        std::memcpy(&got, &out[0], 8);
        std::memcpy(&want, &ref, 8);
        if (got != want || out[1] != out[0]) {
            log_warning("printk_neon_fp64_vortex: FP64 self-check mismatch "
                        "x=%g got=0x%016lx want=0x%016lx",
                        plain[i], (unsigned long)got, (unsigned long)want);
            return false;
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        const double x = double_of_bits(kHighHamming[i]);
        const double lanes[2] = { x, x };
        const float64x2_t y = neon_fma_v2(vld1q_f64(lanes));
        double out[2];
        vst1q_f64(out, y);
        const double ref = scalar_reference(x);
        if (out[0] != ref || out[1] != ref) {
            log_warning("printk_neon_fp64_vortex: FP64 self-check mismatch "
                        "high-Hamming x=0x%016lx",
                        (unsigned long)kHighHamming[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int printk_neon_fp64_vortex_init(struct test *test)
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

static int printk_neon_fp64_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* +128B padding beyond the wrap window: w may reach RING_MASK-8 and the
     * 80B store burst spans [w, w+80] — the pad keeps every burst in-allocation
     * (the wrap mask itself stays the pure corpse shape) */
    std::vector<uint64_t> ring(RING_BYTES / 8 + 16, 0xA5A5A5A5A5A5A5A5ULL);
    std::vector<uint64_t> golden(QWORDS);                  /* FP64 x cargo (bits) */
    std::vector<uint64_t> golden_y(QWORDS);                /* scalar fma golden (bits) */
    std::vector<uint64_t> history(KEEP_ROUNDS * QWORDS);   /* stale-triage: x blocks of the last rounds */
    uint64_t *rp = ring.data();
    uint64_t wptr = random64() & RING_MASK & ~7ULL;        /* random phase, 8B-aligned */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 80B finite-FP64 "message" + scalar fma golden + history */
        for (size_t s = 0; s < QWORDS; ++s) {
            const double x = finite_fp64_from_random(random64());
            std::memcpy(&golden[s], &x, 8);
            const double y = scalar_reference(x);
            std::memcpy(&golden_y[s], &y, 8);
        }

        uint64_t w = wptr;
        w = (w + 8) & RING_MASK;                          /* advance + mask wrap; stays 8B-aligned:
                                                          * RING_MASK+1 = 64K = 8 * 8192 */
        w &= ~7ULL;

        /* five NEON registers as "=w" locals; the compiler allocates v-regs,
         * the asm window pins the corpse load/ring/read-back shape */
        uint64x2_t v0, v1, v2, v3, v4;
        const uint64_t *g = golden.data();
        asm volatile(
            /* five-register parallel block load — the x9..x13 shape, FP64 cargo */
            "ldp  %q[a], %q[b], [%[g], #0]\n\t"
            "ldp  %q[c], %q[d], [%[g], #32]\n\t"
            "ldr  %q[e],       [%[g], #64]\n\t"
            /* ring-buffer store burst: write pointer freshly composed then
             * immediately consumed (the corpse add-composed ring pointer) */
            "add  x20, %[rp], %[w]\n\t"
            "stp  %q[a], %q[b], [x20]\n\t"
            "stp  %q[c], %q[d], [x20, #32]\n\t"
            "str  %q[e],       [x20, #64]\n\t"
            /* immediate read-back — store-to-load back-to-back window */
            "ldp  %q[a], %q[b], [x20]\n\t"
            "ldp  %q[c], %q[d], [x20, #32]\n\t"
            "ldr  %q[e],       [x20, #64]\n\t"
            : [a] "=w"(v0), [b] "=w"(v1), [c] "=w"(v2), [d] "=w"(v3), [e] "=w"(v4)
            : [g] "r"(g), [rp] "r"(rp), [w] "r"(w)
            : "x20", "memory");

        wptr = w;

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[5] = { v0, v1, v2, v3, v4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: NEON FP64 block miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, round, s);
                } else {
                    /* stale hunt: match the read-back against the golden slots
                     * of the last KEEP_ROUNDS rounds. Round x lives at
                     * history[x % KEEP_ROUNDS]; r counts back from the newest. */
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
                        report_fail_msg("%s: NEON FP64 block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the NEON datapath)",
                                        test->id, round, s, (unsigned long)got,
                                        (unsigned long)golden[s]);
                }
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face: feed the ACTUAL read-back values through
         * the NEON fma chain and compare against the scalar golden. Stage 1
         * just proved the x's match, so any mismatch here sits on the FP64
         * compute face. */
        for (size_t p = 0; p < NBLOCK; ++p) {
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

        /* commit this round's golden x into the history ring for future stale hunts */
        memcpy(&history[(round % KEEP_ROUNDS) * QWORDS], golden.data(), sizeof(golden));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int printk_neon_fp64_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_neon_fp64_vortex, "printk-shaped NEON FP64 vortex (NEON+FP64 extension of printk_neon_vortex, house recipe of memcpy_l2_cache_size_neon_fp64): the vprintk_emit+0x2d8 five-register corpse shape asm-pinned (ldp q/ldp q/ldr q 80-byte block -> masked-ring stp/stp/str burst -> immediate read-back) carrying FINITE FP64 doubles, two detection faces — stage-1 LSU byte-exact compare vs the independent golden (ZERO/STALE/GARBAGE triage) and stage-2 FP64-ALU compare of the fma chain vaddq/vmulq/vfmaq y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back values against a scalar volatile std::fma golden — a swap on the load-return path OR the FP64 datapath is caught and attributed; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_fp64_vortex_init,
    .test_run = printk_neon_fp64_vortex_run,
    .test_cleanup = printk_neon_fp64_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
