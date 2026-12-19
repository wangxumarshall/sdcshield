/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_mlp_k2 / chase_neon_mlp_k4 / chase_neon_mlp_k8
 * @parblock
 * Multi-ring dependent-chain chase, K rings in flight (2026-12-03).
 *
 * The panic-reverse profile's priority-2 unrealized proposal
 * (docs/cases/0203-sdc-profile-panic-reverse-20261201.md §5: the
 * source-point exposure axis is "long latency × MLP" — this
 * battery multiplies the MLP leg). The single-ring chassis
 * (chase_neon_vortex_intr, the rowmajor-family pinned-load
 * encoding of the 0102 46/51 champion chain / this machine's
 * 10-30 panic shape) walks ONE three-leg dependent chain per
 * round; this battery walks K INDEPENDENT chains per round:
 *
 *   PHASE A (the MLP multiplication itself): K back-to-back
 *   leg-1 table loads, all issued, none consumed — K offsets in
 *   flight in K distinct GPRs;
 *   PHASE B: K leg-2 address computes + K back-to-back leg-3
 *   NEON cargo fetches (ldr %q0 house pin), each waiting only on
 *   its OWN ring's leg-1 — the round's outstanding-load depth is
 *   K x the single-ring chassis.
 *
 * Per the user's 2026-12-03 directive: rowmajor-family pinned
 * instruction forms (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm
 * volatile house pins, "=w"/"=r" compiler-allocated registers,
 * zero literal register numbers), random input values, NEON cargo
 * (uint64x2_t), C++. The K rings' states are simultaneously live,
 * so the compiler must hold them in DIFFERENT registers —
 * verified by the objdump gate (K distinct q registers on leg-3,
 * K distinct GPRs on leg-1, every leg-1 load issued before the
 * first leg-3 fetch). Should the array form ever spill, the
 * fallback is per-ring explicitly named variables (same house
 * pins), until the gate passes.
 *
 * Slot draws are WITHOUT replacement (rejection redraw): with
 * K=8 of SLOTS=64 a birthday collision is ~36% per round and
 * would let ring B's cargo write overwrite ring A's golden — a
 * false GARBAGE — so colliding draws are redrawn until distinct.
 *
 * Detection machinery inherited verbatim from the single-ring
 * chassis: stage-1 LSU face (byte-exact compare, ZERO / WRONG-SLOT
 * all-slots shadow location / GARBAGE triage — every message
 * carries the ring index for window attribution), stage-2 ROT-ALU
 * face (read-back cargo x fresh second source through
 * vaddq/veorq/vandq/vorrq phase=round%4 vs pure scalar C golden,
 * issue #373 discipline), dead load at round top (the family
 * 55-record signature), back-to-back double store (temp+results).
 *
 * Alternating sweep order: NOT APPLICABLE — the walk is a random
 * slot sequence, far beyond two-way alternation (inherited
 * honestly from the chassis).
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * not a miscompare, exactly as it was for its victims.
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
static int chase_neon_mlp_run_impl(struct test *test, int cpu)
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

        /* 1. draw K DISTINCT slots (rejection redraw — a birthday collision would
         *    let one ring's cargo write overwrite another ring's golden), then
         *    fresh random cargo, fresh second source and the scalar golden per ring */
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

        /* 2. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 3. PHASE A — the MLP multiplication: K back-to-back leg-1 table loads,
         *    all issued, NONE consumed yet. Rings are independent (distinct
         *    slots, distinct table entries), so every load is outstanding while
         *    the others fly. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;   /* legs 1 + mask */

        /* 4. PHASE B — K leg-2 address computes + K back-to-back leg-3 NEON cargo
         *    fetches; each fetch waits only on its OWN ring's leg-1 (asm volatile
         *    program order keeps the K fetches consecutive). */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);   /* legs 2 + 3 */

        /* 5. stage 1 — per-ring LSU face: byte-exact compare + triage, every
         *    message carries the ring index (window attribution) */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: K=%zu ring=%zu dependent-chain NEON cargo "
                                    "miscompare round=%zu slot=%zu ZERO capture",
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
                        report_fail_msg("%s: K=%zu ring=%zu dependent-chain NEON cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "— folded leg-1 offset (masked garbage) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, K, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: K=%zu ring=%zu dependent-chain NEON cargo "
                                        "miscompare round=%zu slot=%zu "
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

        /* 6. stage 2 — per-ring rotating-ALU face: the ACTUAL read-back cargo
         *    through the phase-selected integer op vs the scalar golden; stage 1
         *    just matched the cargo, so a mismatch here sits on the integer ALU
         *    face. Results double-stored back-to-back (temp + results). */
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

static int chase_neon_mlp_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int chase_neon_mlp_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_mlp_k2_run(struct test *test, int cpu)
{ return chase_neon_mlp_run_impl<2>(test, cpu); }
static int chase_neon_mlp_k4_run(struct test *test, int cpu)
{ return chase_neon_mlp_run_impl<4>(test, cpu); }
static int chase_neon_mlp_k8_run(struct test *test, int cpu)
{ return chase_neon_mlp_run_impl<8>(test, cpu); }

DECLARE_TEST(chase_neon_mlp_k2, "multi-ring dependent-chain chase, K=2 rings in flight (panic-rev profile priority-2, the MLP-multiplication axis): the single-ring pinned chassis walked one three-leg chain per round, this battery walks K independent chains — K back-to-back leg-1 table loads all issued none consumed, then K back-to-back leg-3 NEON cargo fetches each waiting only on its own ring; rowmajor-family house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), distinct-slot rejection redraw, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU verified face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_init,
    .test_run = chase_neon_mlp_k2_run,
    .test_cleanup = chase_neon_mlp_cleanup,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_mlp_k4, "multi-ring dependent-chain chase, K=4 rings in flight (panic-rev profile priority-2, the MLP-multiplication axis): the single-ring pinned chassis walked one three-leg chain per round, this battery walks K independent chains — K back-to-back leg-1 table loads all issued none consumed, then K back-to-back leg-3 NEON cargo fetches each waiting only on its own ring; rowmajor-family house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), distinct-slot rejection redraw, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU verified face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_init,
    .test_run = chase_neon_mlp_k4_run,
    .test_cleanup = chase_neon_mlp_cleanup,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_mlp_k8, "multi-ring dependent-chain chase, K=8 rings in flight (panic-rev profile priority-2, the MLP-multiplication axis): the single-ring pinned chassis walked one three-leg chain per round, this battery walks K independent chains — K back-to-back leg-1 table loads all issued none consumed, then K back-to-back leg-3 NEON cargo fetches each waiting only on its own ring; rowmajor-family house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), distinct-slot rejection redraw, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU verified face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_init,
    .test_run = chase_neon_mlp_k8_run,
    .test_cleanup = chase_neon_mlp_cleanup,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
