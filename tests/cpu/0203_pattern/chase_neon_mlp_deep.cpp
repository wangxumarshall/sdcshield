/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_mlp_k16 / chase_neon_mlp_k24
 * @parblock
 * MLP depth pushed to the ceiling (0203_test family, variant V4 —
 * 2026-12-04).
 *
 * chase_neon_mlp_k{2,4,8} walked the MLP-multiplication axis at depths
 * 2/4/8; this battery extends the SAME chassis to K=16/24 — the
 * depth where the outstanding-load window is expected to meet the
 * core's LSU in-flight ceiling. The 920's actual maximum outstanding
 * load count is not published; typical server microarchitectures
 * sustain 16-24. Beyond the ceiling the extra issues simply queue
 * (structural backpressure) — the already-issued window is NOT
 * narrowed, so the deeper battery can only widen or hold the exposure
 * window, never shrink it. The depth where throughput stops rising
 * between these two tiers is itself a measured datapoint for the
 * family (see header note in tests/cpu/0203_test/README.md).
 *
 * Chassis inherited verbatim from chase_neon_mlp (the single-ring
 * pinned chassis walked one three-leg chain; the battery walks K
 * INDEPENDENT chains per round): PHASE A issues K back-to-back leg-1
 * table loads, all issued, none consumed; PHASE B issues K leg-2
 * address computes + K back-to-back leg-3 NEON cargo fetches, each
 * waiting only on its OWN ring's leg-1.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data
 * (random64 goldens). Slot draws are WITHOUT replacement (rejection
 * redraw, budget 100 — at K=24 the expected redraw count is
 * sum k/64 over k<24 ~= 4.5, well inside the budget).
 *
 * Register-keeping disclosure (honest boundary specific to the deep
 * tiers): at K=8 the chassis demonstrated K distinct GPRs holding
 * the leg-1 results and K distinct q registers holding the leg-3
 * results. At K=16/24 GCC's default cost model ROLLS the two phases
 * into loops (measured, first build: PHASE A as a `cmp #K; b.ne`
 * loop) — the static back-to-back issue window disappears. The
 * loops therefore carry `#pragma GCC unroll 24`, after which the
 * measured window structure is: K leg-1 loads unrolled with
 * DISTINCT GPRs (K=24 spans x0..x18 + x21..x27) interleaved only
 * with the NEXT ring's index read and address add (zero consumption
 * dependencies), ALL issued before the first leg-3 fetch — and the
 * offset masks are deferred entirely into PHASE B, making the
 * issue window PURER than the K=8 chassis (whose masks interleave
 * with the loads). The leg-3 results reuse q0 with a stack bridge
 * (24 distinct q registers cannot survive alongside the second
 * sources and rotating-ALU temporaries) — the exposure axis this
 * variant multiplies is the outstanding leg-1 window, which does
 * not depend on the leg-3 register residency; that residency is
 * reported as measured, not asserted.
 *
 * Detection machinery inherited verbatim: stage-1 LSU face
 * (byte-exact compare, ZERO / WRONG-SLOT all-slots shadow location /
 * GARBAGE triage — every message carries the ring index), stage-2
 * ROT-ALU face (read-back cargo x fresh second source through
 * vaddq/veorq/vandq/vorrq phase=round%4 vs pure scalar C golden,
 * issue #373 discipline), dead load at round top (family 55-record
 * signature), back-to-back double store (temp+results).
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform and
 * dereferences a wild address — that fault mode is a crash, not a
 * miscompare, exactly as it was for its victims.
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
static constexpr size_t   MAX_REDRAW   = 100;   /* rejection-redraw budget (see header) */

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

template <size_t K>
static int chase_neon_mlp_deep_run_impl(struct test *test, int cpu)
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

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. draw K DISTINCT slots (rejection redraw — a birthday collision
         *    would let one ring's cargo write overwrite another ring's golden) */
        uint64_t want_idx[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                const uint64_t d = random64() % SLOTS;
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_idx[j] == d);
                if (!dup) {
                    want_idx[k] = d;
                    break;
                }
                if (++redraws > MAX_REDRAW) {
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu "
                                    "(impossible barring an RNG fault)",
                                    test->id, k);
                    return EXIT_FAILURE;
                }
            }
        }
        /* 2. fresh random cargo, fresh second source and the scalar golden
         *    per ring; goldens written to the drawn slots + shadow sync */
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

        /* 4. PHASE A — the MLP multiplication: K back-to-back leg-1 table
         *    loads, all issued, NONE consumed yet. At K=16/24 the depth is
         *    expected to meet the LSU in-flight ceiling; excess issues queue
         *    (structural backpressure) without narrowing the issued window. */
        uint64_t off[K];
#pragma GCC unroll 24
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;   /* legs 1 + mask */

#ifdef INJ1    /* leg-1 corrupted: folded onto the adjacent legal slot */
        off[0] = ((want_idx[0] + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 5. PHASE B — K leg-2 address computes + K back-to-back leg-3 NEON
         *    cargo fetches; each fetch waits only on its OWN ring's leg-1. */
        uint64x2_t got[K];
#pragma GCC unroll 24
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);   /* legs 2 + 3 */

#ifdef INJ2    /* leg-3 cargo zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[0], g, sizeof(g)); }
#endif

        /* 6. stage 1 — per-ring LSU face: byte-exact compare + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: K=%zu ring=%zu deep-MLP dependent-chain NEON "
                                    "cargo miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, K, k, round, (size_t)want_idx[k]);
                } else {
                    /* wrong-slot hunt: locate the read-back among all 64 slots'
                     * shadows — a folded garbage offset lands on a real slot */
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: K=%zu ring=%zu deep-MLP dependent-chain NEON "
                                        "cargo miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "— folded leg-1 offset (masked garbage) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, K, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: K=%zu ring=%zu deep-MLP dependent-chain NEON "
                                        "cargo miscompare round=%zu slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON load)",
                                        test->id, K, k, round, (size_t)want_idx[k],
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

        /* 7. stage 2 — per-ring rotating-ALU face: the ACTUAL read-back cargo
         *    through the phase-selected integer op vs the scalar golden;
         *    stage 1 just matched the cargo, so a mismatch here sits on the
         *    integer ALU face. Results double-stored back-to-back. */
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: K=%zu ring=%zu ROT-ALU miscompare round=%zu "
                                    "slot=%zu phase=%d (read-back cargo matched "
                                    "golden — corruption on the integer ALU face "
                                    "vaddq/veorq/vandq/vorrq) got=0x%016lx want=0x%016lx",
                                    test->id, K, k, round, (size_t)want_idx[k], phase,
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

static int chase_neon_mlp_deep_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int chase_neon_mlp_deep_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_mlp_k16_run(struct test *test, int cpu)
{ return chase_neon_mlp_deep_run_impl<16>(test, cpu); }
static int chase_neon_mlp_k24_run(struct test *test, int cpu)
{ return chase_neon_mlp_deep_run_impl<24>(test, cpu); }

DECLARE_TEST(chase_neon_mlp_k16, "multi-ring dependent-chain chase pushed to the in-flight ceiling, K=16 rings (0203_test family variant V4, the depth axis chase_neon_mlp_k{2,4,8} did not reach): K back-to-back leg-1 table loads all issued none consumed, then K back-to-back leg-3 NEON cargo fetches each waiting only on its own ring; beyond the core's LSU outstanding-load ceiling the excess issues queue (structural backpressure) without narrowing the issued window — the depth where throughput stops rising between K=16 and K=24 is itself a measured datapoint; house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), distinct-slot rejection redraw, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU verified face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; honest register-keeping disclosure: at this depth GCC rolls the phases into loops by default — the loops carry #pragma GCC unroll 24, after which the measured window is K unrolled leg-1 loads in DISTINCT GPRs all issued before the first leg-3 with the masks deferred entirely into PHASE B (purer than the K=8 chassis), while the leg-3 results reuse q0 through a stack bridge — the outstanding leg-1 window does not depend on leg-3 register residency; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_deep_init,
    .test_run = chase_neon_mlp_k16_run,
    .test_cleanup = chase_neon_mlp_deep_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_mlp_k24, "multi-ring dependent-chain chase pushed to the in-flight ceiling, K=24 rings (0203_test family variant V4, the depth axis chase_neon_mlp_k{2,4,8} did not reach): K back-to-back leg-1 table loads all issued none consumed, then K back-to-back leg-3 NEON cargo fetches each waiting only on its own ring; beyond the core's LSU outstanding-load ceiling the excess issues queue (structural backpressure) without narrowing the issued window — the depth where throughput stops rising between K=16 and K=24 is itself a measured datapoint; house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), distinct-slot rejection redraw, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU verified face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; honest register-keeping disclosure: at this depth GCC rolls the phases into loops by default — the loops carry #pragma GCC unroll 24, after which the measured window is K unrolled leg-1 loads in DISTINCT GPRs all issued before the first leg-3 with the masks deferred entirely into PHASE B (purer than the K=8 chassis), while the leg-3 results reuse q0 through a stack bridge — the outstanding leg-1 window does not depend on leg-3 register residency; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_deep_init,
    .test_run = chase_neon_mlp_k24_run,
    .test_cleanup = chase_neon_mlp_deep_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
