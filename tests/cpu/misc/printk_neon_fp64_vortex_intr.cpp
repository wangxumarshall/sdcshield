/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_fp64_vortex_intr
 * @parblock
 * printk-shaped NEON FP64 vortex sentinel, rowmajor-family load
 * encoding (2026-12-02, user directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics
 * twin of printk_neon_fp64_vortex (one empty asm compiler fence);
 * after the full 6x1h zero-hit soak (run-logs/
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
 * (asm-volatile opacity prevents compile-time forwarding and store
 * elimination by itself).
 *
 * Rowmicroarchitecture context grafted per the user's directive:
 *   - dead load at the top of every round (scratch buffer, result
 *     unused, asm-pinned against DCE — the family's 55-record
 *     signature);
 *   - rotating ALU: superseded here by the EXISTING FP64 compute
 *     face — stage 2 already runs the read-back through
 *     vaddq_f64/vmulq_f64/vfmaq_f64 (y = fma(x, x + 1.5, x * 0.5))
 *     against a scalar volatile std::fma golden; it is kept
 *     verbatim;
 *   - back-to-back double store of the stage-2 results (temp +
 *     results buffers, store density; hot compare in-register);
 *   - alternating read-back sweep order: even rounds ascend
 *     (0..4), odd rounds descend (4..0) — the rowmajor
 *     forward-progress element.
 *
 * Both detection faces are unchanged from the FP64 recipe
 * (memcpy_l2_cache_size_neon_fp64 house lineage):
 *   1. LSU face: stage-1 byte-exact golden compare (ZERO / STALE /
 *      GARBAGE triage);
 *   2. FP64-ALU face: stage-2 fma chain on the ACTUAL read-back,
 *      scalar golden, FP64-ALU triage arm — stage 1 passed but
 *      stage 2 mismatched = corruption on the FP64 compute face.
 *
 * Data plane honesty (inherited): finite_fp64_from_random — exponent
 * pinned into [1023-8, 1023+8] so x+1.5 / x*0.5 / fma all stay
 * finite; payload entropy lower than the pure-random twin's in the
 * exponent field (the price of a bit-exact FP64 golden). Init runs a
 * per-host methodology self-check that FAILS the test on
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
static constexpr size_t SCRATCH_VECS = 8;              /* dead-load target (power of two) */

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
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(NBLOCK * 2);               /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(NBLOCK * 2);            /* stage-2 double-store: second twin */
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

        /* rowmajor signature: dead load at the top — result unused, asm-pinned */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* five parallel pinned loads — the x9..x13 corpse shape */
        const uint64x2_t v0 = load_vec(g + 0);
        const uint64x2_t v1 = load_vec(g + 2);
        const uint64x2_t v2 = load_vec(g + 4);
        const uint64x2_t v3 = load_vec(g + 6);
        const uint64x2_t v4 = load_vec(g + 8);

        /* ring-buffer store burst (stores stay intrinsics) */
        vst1q_u64(slot + 0, v0);
        vst1q_u64(slot + 2, v1);
        vst1q_u64(slot + 4, v2);
        vst1q_u64(slot + 6, v3);
        vst1q_u64(slot + 8, v4);

        /* immediate pinned read-back, alternating sweep order (even
         * ascending, odd descending); asm opacity needs no fence */
        uint64x2_t r0, r1, r2, r3, r4;
        if ((round & 1) == 0) {
            r0 = load_vec(slot + 0); r1 = load_vec(slot + 2); r2 = load_vec(slot + 4);
            r3 = load_vec(slot + 6); r4 = load_vec(slot + 8);
        } else {
            /* descending EXECUTION order; the variable<->slot mapping stays
             * fixed (r0 always carries slot+0) */
            r4 = load_vec(slot + 8); r3 = load_vec(slot + 6); r2 = load_vec(slot + 4);
            r1 = load_vec(slot + 2); r0 = load_vec(slot + 0);
        }

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        const uint64x2_t rb[5] = { r0, r1, r2, r3, r4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: pinned-load NEON FP64 block miscompare round=%zu slot=%zu ZERO capture",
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
                        report_fail_msg("%s: pinned-load NEON FP64 block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: pinned-load NEON FP64 block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the pinned-form "
                                        "NEON load path)",
                                        test->id, round, s, (unsigned long)got,
                                        (unsigned long)golden[s]);
                }
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — FP64-ALU face (unchanged recipe): the ACTUAL read-back
         * values through the NEON fma chain vs the scalar golden; results
         * now double-stored back-to-back (temp + results) for the rowmajor
         * store-density element */
        for (size_t p = 0; p < NBLOCK; ++p) {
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

        /* commit this round's golden x into the history ring for future stale hunts */
        memcpy(&history[(round % KEEP_ROUNDS) * QWORDS], golden.data(), sizeof(golden));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int printk_neon_fp64_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_neon_fp64_vortex_intr, "printk-shaped NEON FP64 vortex, rowmajor-family pinned-load encoding (converted 2026-12-02 after the pure-intrinsics window soaked 6x1h zero-hit): every window load pinned as the house single-LDR form (q register compiler-allocated, zero literal register numbers), dead load at loop top (asm anti-DCE), alternating read-back sweep order, back-to-back double store of stage-2 results; both detection faces unchanged — stage-1 LSU byte-exact golden compare (ZERO/STALE/GARBAGE) and stage-2 FP64-ALU fma chain y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_fp64_vortex_intr_init,
    .test_run = printk_neon_fp64_vortex_intr_run,
    .test_cleanup = printk_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
