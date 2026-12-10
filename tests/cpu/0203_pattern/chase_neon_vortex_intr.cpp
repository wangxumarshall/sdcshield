/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_vortex_intr
 * @parblock
 * Dependent-chain vortex sentinel, rowmajor-family load encoding
 * (2026-12-02, user directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics
 * twin of chase_neon_vortex (no asm at all); after the full 6x1h
 * zero-hit soak (run-logs/intr_vortex_6x1h_20261202-1513) the user's
 * escalation directive converted the window to the rowmajor family
 * style — "pin the instruction form, free the registers" (the
 * neon_rot_ldr_at_top lineage that HIT on this machine 2026-11-01,
 * ttf 8.9s, and produced the 0102 fp64_dump champion). Every window
 * load is now a house pin:
 *
 *   - leg-3 cargo and the second source via load_vec
 *       (asm volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory"))
 *   - leg-1 table lookup via load_u64
 *       (asm volatile ("ldr %0, [%1]"  : "=r"(res) : "r"(addr) : "memory"))
 *
 * — single-LDR instruction forms pinned, registers compiler-allocated
 * ("=w" / "=r"), zero literal register numbers in either asm text.
 * The leg-1 -> leg-3 address dependency stays semantic (the cargo
 * address is computed from the table load's result), the compiler
 * must keep it, and asm opacity still makes compile-time forwarding
 * impossible — no compiler fence anywhere.
 *
 * Rowmicroarchitecture context grafted per the user's directive:
 *   - dead load at the top of every round (scratch buffer, result
 *     unused, asm-pinned against DCE — the family's 55-record
 *     signature);
 *   - rotating ALU as a VERIFIED compute face (new stage 2): the plain
 *     twin was a pure move with NO compute face. Stage 2 runs the
 *     read-back cargo through vaddq/veorq/vandq/vorrq (phase =
 *     round % 4) against a fresh random second source, compared
 *     lane-exact against a pure scalar C golden (issue #373). New
 *     triage arm: ROT-ALU;
 *   - back-to-back double store of the stage-2 results (temp +
 *     results buffers, store density; hot compare in-register);
 *   - alternating sweep order: NOT APPLICABLE — the walk is already a
 *     random slot sequence (want_idx = random64() % SLOTS), which
 *     varies the forward-progress position far beyond a two-way
 *     sweep alternation (stated honestly).
 *
 * The champion-chain lineage and detection machinery are unchanged:
 * the 0102 46/51 champion / this machine's 10-30 panic shape, the
 * leg-1 bounding AND mask (legal offsets preserved, garbage folded
 * onto a LEGAL WRONG SLOT), stage-1 byte-exact compare with
 * WRONG-SLOT (all-slots shadow match) / ZERO / GARBAGE triage.
 *
 * Known boundary (inherited, stated honestly): a corruption striking
 * the composed address after the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * exactly as it was for its victims.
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

static int chase_neon_vortex_intr_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_vortex_intr_run(struct test *test, int cpu)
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

    /* shadow copy of every slot's current cargo — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    uint64_t golden[2];
    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */
        /* fresh random index, fresh random cargo, fresh second source + scalar golden */
        uint64_t want_idx = random64() % SLOTS;
        golden[0] = random64();
        golden[1] = random64();
        uint64_t src2[2] = { random64(), random64() };
        uint64_t golden_op[2];
        golden_op[0] = rot_op_scalar(golden[0], src2[0], phase);
        golden_op[1] = rot_op_scalar(golden[1], src2[1], phase);
        memcpy(base + (want_idx * SLOT_STRIDE + CARGO_OFF) / 8, golden, 16);
        memcpy(&shadow[want_idx * 2], golden, 16);

        /* rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* three-leg dependent chain, pinned load forms, registers free:
         * leg 1 (pinned GPR table lookup) -> bounding mask -> leg 2
         * (C++ pointer arithmetic) -> leg 3 (pinned NEON cargo fetch) */
        const uint64_t off = load_u64(&tbl[want_idx]) & OFFSET_MASK;   /* legs 1 + mask */
        const uint64_t *slotp = base + (off + CARGO_OFF) / 8;          /* leg 2 */
        const uint64x2_t got_v = load_vec(slotp);                       /* leg 3 */

        /* stage 1 — LSU face: spill the read-back and compare against golden x */
        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: pinned-chain NEON cargo miscompare round=%zu slot=%zu "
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
                    report_fail_msg("%s: pinned-chain NEON cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: pinned-chain NEON cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the pinned leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }

        /* stage 2 — rotating-ALU face: the ACTUAL read-back cargo through the
         * phase-selected integer op vs the scalar golden; stage 1 just
         * matched the x's, so a mismatch here sits on the integer ALU face.
         * Results double-stored back-to-back (temp + results). */
        {
            const uint64x2_t t = rot_op_vec(got_v, load_vec(src2), phase);
            vst1q_u64(temp.data(), t);
            vst1q_u64(results.data(), t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[j]) {
                    report_fail_msg("%s: ROT-ALU miscompare round=%zu slot=%zu phase=%d (read-back x matched "
                                    "golden — corruption on the integer ALU face vaddq/veorq/vandq/vorrq) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, (size_t)want_idx, phase,
                                    (unsigned long)lanes[j], (unsigned long)golden_op[j]);
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(chase_neon_vortex_intr, "dependent-chain vortex sentinel, rowmajor-family pinned-load encoding (converted 2026-12-02 after the pure-intrinsics window soaked 6x1h zero-hit): leg-1 table lookup and leg-3 cargo fetch pinned as house single-LDR forms (registers compiler-allocated, zero literal register numbers), semantic leg-1-to-leg-3 address dependency kept, bounding mask kept (garbage folds onto a legal wrong slot, WRONG-SLOT located by all-slots shadow match); rowmicroarchitecture context grafted: dead load at loop top (asm anti-DCE), rotating verified ALU face (read-back cargo x fresh second source through vaddq/veorq/vandq/vorrq phase=round%4 vs pure-scalar #373 golden — the plain twin's FIRST compute face), back-to-back double store; stage-1 ZERO/WRONG-SLOT/GARBAGE triage unchanged + new ROT-ALU arm")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_vortex_intr_init,
    .test_run = chase_neon_vortex_intr_run,
    .test_cleanup = chase_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
