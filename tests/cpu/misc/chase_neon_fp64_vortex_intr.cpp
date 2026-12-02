/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_fp64_vortex_intr
 * @parblock
 * Dependent-chain C++-built (compiler-encoded) NEON FP64 cargo vortex
 * sentinel (2026-12-02, user directive: load windows in C++, no fixed
 * inline-assembly windows, no fixed registers).
 *
 * Intrinsics twin of chase_neon_fp64_vortex (same panic lineage and
 * dual-face recipe, see that test's header): the 0102 champion
 * dependent-chain load (46/51 champion there; THIS machine's 10-30
 * 20:57 panic is the same shape, find_busiest_group+0x140 lineage) —
 * where a later load's ADDRESS is computed from an earlier load's
 * RESULT, in COMPILER-GENERATED scheduler code. This twin expresses
 * the chain as PLAIN C++: `tbl[idx]` load, bounding mask, pointer
 * arithmetic, `vld1q_u64` cargo fetch. ZERO hand-written window
 * instructions, ZERO pinned registers; the dependency is SEMANTIC (the
 * cargo address is computed from the table load's result), so the
 * compiler must keep it. Per the house 2026-11-25 paradigm note
 * (ldp_stp_cpy_p08_intr) this is the field-relevant arm of the
 * encoding-discrimination pair.
 *
 * No anti-forwarding fence is needed here (unique among the _intr
 * twins): the read-back load's address is data-dependent on the leg-1
 * load result (runtime data the compiler cannot resolve), so
 * compile-time store-to-load forwarding is impossible by construction.
 * This file contains NO asm at all.
 *
 * Both detection faces of the FP64 recipe
 * (memcpy_l2_cache_size_neon_fp64 house lineage):
 *   1. LSU face: leg 3 fetches a 128-bit block of FINITE FP64 doubles;
 *      stage-1 byte-exact compare against the golden cargo (WRONG-SLOT
 *      located by the all-slots shadow match / ZERO / GARBAGE triage,
 *      the detector-transform bounding mask kept so garbage offsets
 *      fold onto a LEGAL WRONG SLOT).
 *   2. FP64-ALU face: the values that ACTUALLY came back through the
 *      NEON FP64 chain y = fma(x, x + 1.5, x * 0.5)
 *      [vaddq_f64/vmulq_f64/vfmaq_f64], compared byte-exact against a
 *      scalar volatile std::fma golden. Stage 1 passed but stage 2
 *      mismatches = corruption on the FP64 compute face; both stages
 *      consume the live read-back data, so a swap on EITHER the
 *      load-return path or the FP64 ALU datapath is caught and
 *      attributed.
 *
 * Data plane honesty (inherited): finite_fp64_from_random — exponent
 * pinned into [1023-8, 1023+8]; payload entropy lower than the
 * pure-random twin's in the exponent field (the price of a bit-exact
 * FP64 golden). Init runs a per-host methodology self-check that FAILS
 * the test on disagreement.
 *
 * Known boundary (inherited, stated honestly): a corruption striking
 * leg 2's composed address after the mask escapes the bounding
 * transform and dereferences a wild address — that fault mode is a
 * crash, exactly as it was for its victims.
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
            log_warning("chase_neon_fp64_vortex_intr: FP64 self-check mismatch x=%g",
                        plain[i]);
            return false;
        }
    }
    return true;
}
} // namespace
#endif /* __aarch64__ */

static int chase_neon_fp64_vortex_intr_init(struct test *test)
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

static int chase_neon_fp64_vortex_intr_run(struct test *test, int cpu)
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

        /* C++-built three-leg dependent chain, compiler-encoded end to end;
         * the leg-3 address depends on the leg-1 load result — semantic
         * dependency the compiler must keep, compile-time forwarding
         * impossible. NO asm in this file at all. */
        const uint64_t off = tbl[want_idx] & OFFSET_MASK;            /* legs 1 + mask */
        const uint64_t *slotp = base + (off + CARGO_OFF) / 8;        /* leg 2 */
        const uint64x2_t got_v = vld1q_u64(slotp);                   /* leg 3 */

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: C++-built dependent-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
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
                    report_fail_msg("%s: C++-built dependent-chain NEON FP64 cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: C++-built dependent-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the compiler-built leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }

        /* stage 2 — FP64-ALU face: the ACTUAL read-back values through the
         * NEON fma chain vs the scalar golden */
        {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(got_v));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[j]) {
                    report_fail_msg("%s: C++-built FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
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

static int chase_neon_fp64_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(chase_neon_fp64_vortex_intr, "C++-built (compiler-encoded) dependent-chain NEON FP64 cargo vortex (intrinsics twin of chase_neon_fp64_vortex, house 2026-11-25 paradigm: the champion scheduler chain was compiler-generated code): tbl[idx] load -> bounding-mask -> pointer arithmetic -> vld1q_u64 cargo fetch expressed as PLAIN C++ with a semantic leg-1-to-leg-3 address dependency — ZERO hand-written window instructions, ZERO pinned registers, NO asm at all (data-dependent load address makes compile-time forwarding impossible) — with BOTH detection faces: stage-1 LSU byte-exact compare with WRONG-SLOT/ZERO/GARBAGE triage (wrong slot located by all-slots shadow match) and stage-2 FP64-ALU compare of the fma chain y=fma(x,x+1.5,x*0.5) on the ACTUAL read-back against a scalar volatile std::fma golden; the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_fp64_vortex_intr_init,
    .test_run = chase_neon_fp64_vortex_intr_run,
    .test_cleanup = chase_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
