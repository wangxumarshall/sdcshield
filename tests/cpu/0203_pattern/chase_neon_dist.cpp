/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_dist1 / chase_neon_dist8 / chase_neon_dist32 / chase_neon_dist128
 * @parblock
 * Load-use distance scan (0203_test family, variant V10 — 2026-12-04).
 *
 * A load's value travels two physically different roads from the
 * load-return path to its consumer: the short forwarding bypass
 * (consumer within a few instructions) and the register-file
 * write-back (consumer much later). The chase batteries so far sit
 * at the two ENDS of that spectrum only — the vortex chassis
 * consumes immediately, the MLP batteries delay by construction.
 * This battery scans the MIDDLE: between leg-1's issue and leg-3's
 * consuming fetch, D independent random 128-bit pad loads are issued
 * (each its own address, each verified against its own golden — the
 * pads are a detection surface in their own right, not just filler).
 *
 *   d=1:    the forwarding bypass — leg-1's value is likely still in
 *           the bypass network when leg-3 waits on it;
 *   d=128:  the register file — long decayed from any bypass, the
 *           value must have settled in architectural state;
 *   d=8/32: the middle, where the crossover actually lives.
 *
 * Detection faces: stage-1 (leg-3 cargo vs golden, ZERO / WRONG-SLOT
 * / GARBAGE triage with ring attribution — a corrupted leg-1 folds
 * onto a wrong slot), the PAD face (every pad load vs its write-time
 * golden, ZERO / GARBAGE with the pad index — a corruption on the
 * distance filler itself), and stage-2 ROT-ALU (issue #373
 * discipline). Dead load at round top, back-to-back double store.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data.
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash, not
 * a miscompare, exactly as it was for its victims. Distance
 * boundary, disclosed: the pads are independent loads between issue
 * and consume; the hardware may still co-schedule them differently
 * than the program order suggests — the distance is the STATIC
 * program-order distance, the dynamic window is the micro-
 * architecture's to decide.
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

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t SLOT_STRIDE = 256;     /* sparse layout (sd_rq-geometry flavor) */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;  /* 0x3F00: keeps every
                                                                     * legal slot-aligned offset,
                                                                     * folds garbage onto one */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */
static constexpr size_t   MAX_REDRAW   = 100;   /* rejection-redraw budget */
static constexpr size_t   K = 8;                 /* MLP depth for the chase rings */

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

static inline uint64x2_t rot_op_vec(uint64x2_t a, uint64x2_t b, int phase) {
    switch (phase) {
        case 0: return vaddq_u64(a, b);
        case 1: return veorq_u64(a, b);
        case 2: return vandq_u64(a, b);
        default: return vorrq_u64(a, b);
    }
}
static inline uint64_t rot_op_scalar(uint64_t a, uint64_t b, int phase) {
    switch (phase) {
        case 0: return a + b;
        case 1: return a ^ b;
        case 2: return a & b;
        default: return a | b;
    }
}
} // namespace
#endif /* __aarch64__ */

template <size_t D>
static int chase_neon_dist_run_impl(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

    /* sparse cargo region: slot i lives at base + i*SLOT_STRIDE + CARGO_OFF */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* leg-1 table: entry i = slot i's layout offset */
    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * SLOT_STRIDE);

    /* shadow copy of every slot's current cargo — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    /* the distance pads: D independent 128-bit blocks, refreshed every
     * round — each pad is a verified load in its own right */
    std::vector<uint64_t> pads(D * 2);
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. refresh the pads with fresh random data */
        uint64_t pad_gold[D][2];
        for (size_t d = 0; d < D; ++d) {
            pad_gold[d][0] = random64();
            pad_gold[d][1] = random64();
            memcpy(&pads[d * 2], pad_gold[d], 16);
        }

        /* 2. draw K DISTINCT slots + fresh goldens (mlp chassis) */
        uint64_t want_idx[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                const uint64_t dr = random64() % SLOTS;
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_idx[j] == dr);
                if (!dup) {
                    want_idx[k] = dr;
                    break;
                }
                if (++redraws > MAX_REDRAW) {
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu",
                                    test->id, k);
                    return EXIT_FAILURE;
                }
            }
        }
        uint64_t golden[K][2];
        uint64_t src2[K][2];
        uint64_t golden_op[K][2];
        for (size_t k = 0; k < K; ++k) {
            golden[k][0] = random64();
            golden[k][1] = random64();
            src2[k][0] = random64();
            src2[k][1] = random64();
            golden_op[k][0] = rot_op_scalar(golden[k][0], src2[k][0], phase);
            golden_op[k][1] = rot_op_scalar(golden[k][1], src2[k][1], phase);
            memcpy(base + (want_idx[k] * SLOT_STRIDE + CARGO_OFF) / 8, golden[k], 16);
            memcpy(&shadow[want_idx[k] * 2], golden[k], 16);
        }

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. PHASE A — K back-to-back leg-1 table loads, none consumed. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;   /* legs 1 + mask */

        /* 5. THE DISTANCE — D independent pad loads between leg-1's issue
         *    and leg-3's consuming fetch: d=1 keeps leg-1 near the
         *    forwarding bypass, d=128 forces the register-file road. */
        uint64x2_t pad_got[D];
#pragma GCC unroll 32
        for (size_t d = 0; d < D; ++d)
            pad_got[d] = load_vec(&pads[d * 2]);
#ifdef INJ5    /* a pad load corrupted — the distance filler's own face */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&pad_got[D / 2], g, sizeof(g)); }
#endif

        /* 6. PHASE B — K leg-3 NEON cargo fetches, each now D loads away
         *    from its leg-1. */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);   /* legs 2 + 3 */

#ifdef INJ1    /* leg-1 corrupted: folded onto the adjacent legal slot */
        { uint64_t o = ((want_idx[0] + 1) % SLOTS) * SLOT_STRIDE;
          uint64x2_t g = load_vec(base + (o + CARGO_OFF) / 8);
          memcpy(&got[0], &g, sizeof(g)); }
#endif
#ifdef INJ2    /* leg-3 cargo zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[0], g, sizeof(g)); }
#endif

        /* 7. PAD face — every distance filler vs its own golden */
        for (size_t d = 0; d < D; ++d) {
            uint64_t b[2];
            memcpy(b, &pad_got[d], sizeof(b));
            if (b[0] != pad_gold[d][0] || b[1] != pad_gold[d][1]) {
                if (b[0] == 0 && b[1] == 0)
                    report_fail_msg("%s: pad load %zu/%d miscompare round=%zu "
                                    "ZERO capture (D=%zu distance filler)",
                                    test->id, d, (int)D, round, D);
                else
                    report_fail_msg("%s: pad load %zu/%d miscompare round=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx "
                                    "— GARBAGE (in-flight raw corruption on the "
                                    "pinned pad load, D=%zu distance filler)",
                                    test->id, d, (int)D, round,
                                    (unsigned long)b[1], (unsigned long)b[0],
                                    (unsigned long)pad_gold[d][1],
                                    (unsigned long)pad_gold[d][0], D);
                return EXIT_FAILURE;
            }
        }

        /* 8. stage 1 — per-ring LSU face: byte-exact compare + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: D=%zu ring=%zu distance chase NEON cargo "
                                    "miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, D, k, round, (size_t)want_idx[k]);
                } else {
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: D=%zu ring=%zu distance chase NEON cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "— folded leg-1 offset (masked garbage) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, D, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: D=%zu ring=%zu distance chase NEON cargo "
                                        "miscompare round=%zu slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON load)",
                                        test->id, D, k, round, (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                }
                return EXIT_FAILURE;
            }
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        got[0] = veorq_u64(got[0], vdupq_n_u64(1));
#endif

        /* 9. stage 2 — rotating-ALU face; results double-stored. */
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: D=%zu ring=%zu ROT-ALU miscompare round=%zu "
                                    "slot=%zu phase=%d got=0x%016lx want=0x%016lx",
                                    test->id, D, k, round, (size_t)want_idx[k], phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[k][j]);
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_dist_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int chase_neon_dist_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_dist1_run(struct test *test, int cpu)
{ return chase_neon_dist_run_impl<1>(test, cpu); }

DECLARE_TEST(chase_neon_dist1, "load-use distance scan (0203_test family variant V10): a load's value travels two physically different roads from the load-return path to its consumer — the forwarding bypass (short distance) and the register-file write-back (long) — and the existing batteries sit only at the spectrum's ends (vortex consumes immediately, MLP delays by construction); this battery scans the middle, D=1 independent random pad loads issued between leg-1 and the consuming leg-3: every pad is a verified load in its own right (batched compare vs write-time golden, ZERO/GARBAGE with pad index), the chase rings carry the mlp chassis faces (stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU vs pure-scalar #373 golden, dead load at round top, back-to-back double store); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; honest boundary: the distance is the STATIC program-order distance, the dynamic window is the microarchitecture's to decide; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_dist_init,
    .test_run = chase_neon_dist1_run,
    .test_cleanup = chase_neon_dist_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

static int chase_neon_dist8_run(struct test *test, int cpu)
{ return chase_neon_dist_run_impl<8>(test, cpu); }

DECLARE_TEST(chase_neon_dist8, "load-use distance scan (0203_test family variant V10): a load's value travels two physically different roads from the load-return path to its consumer — the forwarding bypass (short distance) and the register-file write-back (long) — and the existing batteries sit only at the spectrum's ends (vortex consumes immediately, MLP delays by construction); this battery scans the middle, D=8 independent random pad loads issued between leg-1 and the consuming leg-3: every pad is a verified load in its own right (batched compare vs write-time golden, ZERO/GARBAGE with pad index), the chase rings carry the mlp chassis faces (stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU vs pure-scalar #373 golden, dead load at round top, back-to-back double store); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; honest boundary: the distance is the STATIC program-order distance, the dynamic window is the microarchitecture's to decide; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_dist_init,
    .test_run = chase_neon_dist8_run,
    .test_cleanup = chase_neon_dist_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

static int chase_neon_dist32_run(struct test *test, int cpu)
{ return chase_neon_dist_run_impl<32>(test, cpu); }

DECLARE_TEST(chase_neon_dist32, "load-use distance scan (0203_test family variant V10): a load's value travels two physically different roads from the load-return path to its consumer — the forwarding bypass (short distance) and the register-file write-back (long) — and the existing batteries sit only at the spectrum's ends (vortex consumes immediately, MLP delays by construction); this battery scans the middle, D=32 independent random pad loads issued between leg-1 and the consuming leg-3: every pad is a verified load in its own right (batched compare vs write-time golden, ZERO/GARBAGE with pad index), the chase rings carry the mlp chassis faces (stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU vs pure-scalar #373 golden, dead load at round top, back-to-back double store); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; honest boundary: the distance is the STATIC program-order distance, the dynamic window is the microarchitecture's to decide; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_dist_init,
    .test_run = chase_neon_dist32_run,
    .test_cleanup = chase_neon_dist_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

static int chase_neon_dist128_run(struct test *test, int cpu)
{ return chase_neon_dist_run_impl<128>(test, cpu); }

DECLARE_TEST(chase_neon_dist128, "load-use distance scan (0203_test family variant V10): a load's value travels two physically different roads from the load-return path to its consumer — the forwarding bypass (short distance) and the register-file write-back (long) — and the existing batteries sit only at the spectrum's ends (vortex consumes immediately, MLP delays by construction); this battery scans the middle, D=128 independent random pad loads issued between leg-1 and the consuming leg-3: every pad is a verified load in its own right (batched compare vs write-time golden, ZERO/GARBAGE with pad index), the chase rings carry the mlp chassis faces (stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU vs pure-scalar #373 golden, dead load at round top, back-to-back double store); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; honest boundary: the distance is the STATIC program-order distance, the dynamic window is the microarchitecture's to decide; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_dist_init,
    .test_run = chase_neon_dist128_run,
    .test_cleanup = chase_neon_dist_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
