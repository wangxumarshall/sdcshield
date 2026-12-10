/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_fp64_vortex_intr
 * @parblock
 * Dependent-chain NEON FP64 cargo vortex sentinel, rowmajor-family
 * load encoding (2026-12-02, user directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics
 * twin of chase_neon_fp64_vortex (no asm at all); after the full
 * 6x1h zero-hit soak (run-logs/intr_vortex_6x1h_20261202-1513) the
 * user's escalation directive converted the window to the rowmajor
 * family style — "pin the instruction form, free the registers"
 * (the neon_rot_ldr_at_top lineage that HIT this machine 2026-11-01,
 * ttf 8.9s; the 0102 fp64_dump champion). Every window load is now a
 * house pin:
 *
 *   - leg-3 cargo via load_vec
 *       (asm volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory"))
 *   - leg-1 table lookup via load_u64
 *       (asm volatile ("ldr %0, [%1]"  : "=r"(res) : "r"(addr) : "memory"))
 *
 * — single-LDR forms pinned, registers compiler-allocated ("=w" /
 * "=r"), zero literal register numbers. The leg-1 -> leg-3 address
 * dependency stays semantic; asm opacity keeps compile-time
 * forwarding impossible — no compiler fence anywhere.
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
 *   - alternating sweep order: NOT APPLICABLE — the walk is already
 *     a random slot sequence (stated honestly).
 *
 * Both detection faces are unchanged from the FP64 recipe
 * (memcpy_l2_cache_size_neon_fp64 house lineage):
 *   1. LSU face: stage-1 byte-exact compare against the golden cargo
 *      (WRONG-SLOT located by the all-slots shadow match / ZERO /
 *      GARBAGE triage, bounding mask kept so garbage offsets fold
 *      onto a LEGAL WRONG SLOT);
 *   2. FP64-ALU face: stage-2 fma chain on the ACTUAL read-back,
 *      scalar golden, FP64-ALU triage arm.
 *
 * Data plane honesty (inherited): finite_fp64_from_random — exponent
 * pinned into [1023-8, 1023+8]; payload entropy lower than the
 * pure-random twin's in the exponent field (the price of a bit-exact
 * FP64 golden). Init runs a per-host methodology self-check that
 * FAILS the test on disagreement.
 *
 * Known boundary (inherited, stated honestly): a corruption striking
 * the composed address after the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * exactly as it was for its victims.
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
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pins: single-LDR forms pinned, registers free */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}
static inline uint64_t load_u64(const void *addr) {
    uint64_t res;
    __asm__ volatile ("ldr %0, [%1]" : "=r"(res) : "r"(addr) : "memory");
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
    /* sparse cargo region: slot i lives at base + i*SLOT_STRIDE + CARGO_OFF */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* leg-1 table: entry i = slot i's layout offset */
    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * SLOT_STRIDE);

    /* shadow copy of every slot's current cargo (finite FP64 doubles as
     * bits) — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i) {
        const double x = finite_fp64_from_random(random64());
        std::memcpy(&shadow[i], &x, 8);
    }
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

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

        /* rowmajor signature: dead load at the top — result unused, asm-pinned */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* three-leg dependent chain, pinned load forms, registers free */
        const uint64_t off = load_u64(&tbl[want_idx]) & OFFSET_MASK;   /* legs 1 + mask */
        const uint64_t *slotp = base + (off + CARGO_OFF) / 8;          /* leg 2 */
        const uint64x2_t got_v = load_vec(slotp);                       /* leg 3 */

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: pinned-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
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
                    report_fail_msg("%s: pinned-chain NEON FP64 cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: pinned-chain NEON FP64 cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the pinned leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }

        /* stage 2 — FP64-ALU face (unchanged recipe): the ACTUAL read-back
         * through the NEON fma chain vs the scalar golden; results
         * double-stored back-to-back (temp + results) */
        {
            const float64x2_t y = neon_fma_v2(vreinterpretq_f64_u64(got_v));
            vst1q_u64(temp.data(), vreinterpretq_u64_f64(y));
            vst1q_u64(results.data(), vreinterpretq_u64_f64(y));
            double lanes[2];
            vst1q_f64(lanes, y);
            uint64_t got[2];
            memcpy(got, lanes, sizeof(got));
            for (size_t j = 0; j < 2; ++j) {
                if (got[j] != golden_y[j]) {
                    report_fail_msg("%s: pinned-chain FP64-ALU miscompare round=%zu slot=%zu (read-back x matched "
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

DECLARE_TEST(chase_neon_fp64_vortex_intr, "dependent-chain NEON FP64 cargo vortex, rowmajor-family pinned-load encoding (converted 2026-12-02 after the pure-intrinsics window soaked 6x1h zero-hit): leg-1 table lookup and leg-3 cargo fetch pinned as house single-LDR forms (registers compiler-allocated, zero literal register numbers), semantic leg-1-to-leg-3 address dependency kept, bounding mask kept (garbage folds onto a legal wrong slot, WRONG-SLOT located by all-slots shadow match); rowmicroarchitecture context grafted: dead load at loop top (asm anti-DCE), back-to-back double store of stage-2 results; both faces unchanged — stage-1 LSU byte-exact compare and stage-2 FP64-ALU fma chain on the ACTUAL read-back against a scalar volatile std::fma golden; exponent-constrained high-Hamming payload, per-host init self-check")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_fp64_vortex_intr_init,
    .test_run = chase_neon_fp64_vortex_intr_run,
    .test_cleanup = chase_neon_fp64_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
