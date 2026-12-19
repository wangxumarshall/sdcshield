/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_fp64_vortex
 * @parblock
 * Dependent-chain NEON FP64 cargo vortex sentinel (2026-12-02).
 *
 * NEON+FP64 extension of chase_neon_vortex (same panic lineage, see that
 * test's header): the 0102 champion dependent-chain load (46/51 champion
 * there; THIS machine's 10-30 20:57 panic is the same shape,
 * find_busiest_group+0x140 lineage):
 *
 *     ldr  x20, [x10, x25, lsl #3]   // leg 1: table lookup -> offset
 *     add  x27, x1, x20              // leg 2: base + offset = address
 *     ldr  x23, [x27, #0x120]        // leg 3: fetch from composed address
 *
 * This extension keeps the three-leg chain verbatim (asm-pinned, with
 * the leg-1 bounding AND mask that folds garbage offsets onto a LEGAL
 * WRONG SLOT) and adds the FP64 faces per the house recipe of
 * memcpy_l2_cache_size_neon_fp64:
 *
 *   1. LSU face (asm window identical to the NEON twin): leg 3 fetches a
 *      128-bit block of FINITE FP64 doubles over the NEON datapath;
 *      stage-1 byte-exact compare against the golden cargo (WRONG-SLOT
 *      located by the all-slots shadow match / ZERO / GARBAGE triage
 *      unchanged).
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
 *
 * Known boundary (inherited, stated honestly): a corruption striking
 * leg 2's ADD result (after the mask) escapes the bounding transform and
 * dereferences a wild address — that fault mode is a crash, exactly as
 * it was for its victims; the mask covers the leg-1 delivery, which is
 * where the 10-30 evidence points.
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

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t SLOT_STRIDE = 256;     /* sparse layout (sd_rq-geometry flavor) */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;  /* 0x3F00: keeps every
                                                                     * legal slot-aligned offset,
                                                                     * folds garbage onto one */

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
            log_warning("chase_neon_fp64_vortex: FP64 self-check mismatch x=%g",
                        plain[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int chase_neon_fp64_vortex_init(struct test *test)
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

static int chase_neon_fp64_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* sparse cargo region: slot i lives at base + i*SLOT_STRIDE + CARGO_OFF;
     * the leading gap mirrors the structure head the champion chain
     * dereferenced past */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* leg-1 table: entry i = slot i's layout offset (static, like the
     * scheduler-domain tables the champion walked) */
    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * SLOT_STRIDE);
    uint64_t *tp_tbl = tbl.data();

    /* shadow copy of every slot's current cargo (finite FP64 doubles as
     * bits) — kept so a wrong-slot capture can be LOCATED without
     * embedding any tag in the data itself */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i) {
        const double x = finite_fp64_from_random(random64());
        std::memcpy(&shadow[i], &x, 8);
    }
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    uint64_t golden[2];    /* FP64 x cargo (bits) */
    uint64_t golden_y[2];  /* scalar fma golden (bits) */
    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh random index and fresh finite-FP64 cargo for the target slot */
        uint64_t want_idx = random64() % SLOTS;
        for (size_t s = 0; s < 2; ++s) {
            const double x = finite_fp64_from_random(random64());
            std::memcpy(&golden[s], &x, 8);
            const double y = scalar_reference(x);
            std::memcpy(&golden_y[s], &y, 8);
        }
        memcpy(base + (want_idx * SLOT_STRIDE + CARGO_OFF) / 8, golden, 16);
        memcpy(&shadow[want_idx * 2], golden, 16);

        uint64x2_t got_v;
        asm volatile(
            /* leg 1: table lookup -> offset (the champion chain's first hop;
             * the load whose in-flight return the 10-30 evidence indicts) */
            "ldr  x20, [%[tbl], %[idx], lsl #3]\n\t"
            /* detector transform: bounding mask — wrong offset -> wrong slot,
             * never a wild address (garbage folds onto a legal slot) */
            "and  x20, x20, %[mask]\n\t"
            /* leg 2: base + offset = composed address */
            "add  x27, %[base], x20\n\t"
            /* leg 3: fetch the FP64 cargo over the NEON datapath (128-bit) */
            "ldr  %q[got], [x27, #0x120]\n\t"
            : [got] "=w"(got_v)
            : [tbl] "r"(tp_tbl), [idx] "r"(want_idx),
              [mask] "r"(OFFSET_MASK), [base] "r"(base)
            : "x20", "x27", "memory");

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: dependent-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
                                "ZERO capture",
                                test->id, round, (size_t)want_idx);
            } else {
                /* wrong-slot hunt: locate the read-back among all 64 slots'
                 * shadows — a folded garbage offset lands on a real slot */
                long hit_slot = -1;
                for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                    if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                        hit_slot = (long)j;
                }
                if (hit_slot >= 0)
                    report_fail_msg("%s: dependent-chain NEON FP64 cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: dependent-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }

        /* stage 2 — FP64-ALU face: the ACTUAL read-back values through the
         * NEON fma chain vs the scalar golden; stage 1 just matched the x's,
         * so a mismatch here sits on the FP64 compute face */
        {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(got_v));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[j]) {
                    report_fail_msg("%s: FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
                                    "golden — corruption on the FP64 compute face vaddq/vmulq/vfmaq) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)got[j],
                                    (unsigned long)golden_y[j]);
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_fp64_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(chase_neon_fp64_vortex, "dependent-chain NEON FP64 cargo vortex (NEON+FP64 extension of chase_neon_vortex, house recipe of memcpy_l2_cache_size_neon_fp64): the three-leg chain ldr x20,[tbl,idx,lsl#3] -> and 0x3F00 bounding mask -> add x27,base,x20 -> ldr q,[x27,#0x120] asm-pinned (the find_busiest_group+0x140 / 10-30-panic shape), leg 3 fetching 128-bit FINITE FP64 cargo — two detection faces: stage-1 LSU byte-exact compare vs the golden with WRONG-SLOT/ZERO/GARBAGE triage (wrong slot located by all-slots shadow match) and stage-2 FP64-ALU compare of the fma chain vaddq/vmulq/vfmaq y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden — load-return OR FP64-datapath corruption caught and attributed; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_fp64_vortex_init,
    .test_run = chase_neon_fp64_vortex_run,
    .test_cleanup = chase_neon_fp64_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
