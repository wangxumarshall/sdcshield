/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_vortex_intr
 * @parblock
 * printk-shaped vortex sentinel, rowmajor-family load encoding
 * (2026-12-02, user directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics twin
 * of printk_neon_vortex (compiler-free load encodings, one empty asm
 * compiler fence); after a full 6x1h soak (run-logs/
 * intr_vortex_6x1h_20261202-1513, all zero hits) the user's escalation
 * directive converted the window to the rowmajor family style —
 * "pin the instruction form, free the registers" — the style of the
 * neon_rot_ldr_at_top lineage that actually HIT on this machine
 * (2026-11-01 neon_rot_ldr_at_top, ttf 8.9s) and on 0102 (the
 * fp64_dump champion). Every window load is now the house load_vec pin:
 *
 *     asm volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory")
 *
 * — the single-LDR instruction form is pinned, the q register is
 * compiler-allocated ("=w"), and the asm text carries ZERO literal
 * register numbers. The empty compiler fence is GONE: asm-volatile
 * loads are opaque to the compiler, so the read-back loads cannot be
 * compile-time-forwarded and the ring stores cannot be eliminated
 * (the same opacity that keeps rowmajor's architecturally-dead load
 * alive — the anti-DCE pin in its original use).
 *
 * The rowmicroarchitecture context elements of the hitting family are
 * grafted in full (per the user's "全家桶" directive):
 *   - dead load at the top of every round (load_vec off a scratch
 *     buffer, result unused — occupies the load-port slot at loop
 *     entry, the family's 55-record signature);
 *   - rotating ALU as a VERIFIED compute face (new stage 2): the plain
 *     twins were pure moves with NO compute face — they could never
 *     see an ALU-plane fault. Stage 2 now runs the read-back vectors
 *     through vaddq/veorq/vandq/vorrq (phase = round % 4) against a
 *     second fresh random source, compared lane-exact against a pure
 *     scalar C golden (issue #373 discipline: golden on the scalar
 *     pipeline, never the NEON units under test). New triage arm:
 *     ROT-ALU (stage 1 passed but stage 2 mismatched = corruption on
 *     the integer ALU face);
 *   - back-to-back double store of the stage-2 results (temp +
 *     results buffers, pure store density; hot compare stays
 *     in-register);
 *   - alternating sweep order: even rounds read the five ring vectors
 *     back ascending (0..4), odd rounds descending (4..0) — the
 *     rowmajor forward-progress-position discrimination element.
 *
 * The panic-lineage shape and all detection machinery are unchanged:
 * the vprintk_emit+0x2d8 five-register corpse geometry (five 16-byte
 * vectors of a pure-random 80B block -> masked-ring store burst ->
 * immediate read-back), stage-1 byte-exact golden compare with
 * ZERO / STALE (KEEP_ROUNDS history hunt) / GARBAGE triage.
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

static constexpr size_t NBLOCK = 5;                  /* five-register corpse shape (x9..x13), widened to q */
static constexpr size_t QWORDS  = NBLOCK * 2;        /* 5 x 16B = 80B = 10 uint64 golden slots */
static constexpr size_t RING_BYTES = 64 * 1024;      /* L1-resident private ring (corpse log-buffer geometry) */
static constexpr size_t RING_MASK  = RING_BYTES - 1; /* masked AND wrap (the corpse x5 shape) */
static constexpr size_t KEEP_ROUNDS = 8;              /* stale-triage history depth */
static constexpr size_t SCRATCH_VECS = 8;             /* dead-load target (power of two) */

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pin: single-LDR form pinned, register free
 * (house neon_rot_ldr_at_top_rowmajor.cpp:49-57 verbatim style) */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

/* rotating-ALU face: phase-selected integer op, vector + scalar forms */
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

static int printk_neon_vortex_intr_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int printk_neon_vortex_intr_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* +128B padding beyond the wrap window: w may reach RING_MASK-8 and the
     * 80B store burst spans [w, w+80] — the pad keeps every burst in-allocation */
    std::vector<uint64_t> ring(RING_BYTES / 8 + 16, 0xA5A5A5A5A5A5A5A5ULL);
    std::vector<uint64_t> golden(QWORDS);
    std::vector<uint64_t> src2(QWORDS);                  /* second random source (rot-ALU face) */
    std::vector<uint64_t> golden_op(QWORDS);              /* scalar-recomputed rot-ALU golden (#373) */
    std::vector<uint64_t> history(KEEP_ROUNDS * QWORDS);  /* stale-triage: golden blocks of the last rounds */
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(NBLOCK * 2);               /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(NBLOCK * 2);            /* stage-2 double-store: second twin */
    uint64_t *rp = ring.data();
    uint64_t wptr = random64() & RING_MASK & ~7ULL;      /* random phase, 8B-aligned */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);              /* rotating-ALU phase */
        /* fresh 80B pure-random "message" + second source + scalar golden */
        for (size_t s = 0; s < QWORDS; ++s) {
            golden[s] = random64();
            src2[s] = random64();
            golden_op[s] = rot_op_scalar(golden[s], src2[s], phase);
        }

        uint64_t w = wptr;
        w = (w + 8) & RING_MASK;                          /* advance + mask wrap; stays 8B-aligned:
                                                          * RING_MASK+1 = 64K = 8 * 8192 */
        w &= ~7ULL;
        wptr = w;
        uint64_t *slot = rp + (w / 8);
        const uint64_t *g = golden.data();
        const uint64_t *s2 = src2.data();

        /* rowmajor signature: dead load at the top — result unused, kept
         * alive by the asm pin (anti-DCE), occupying the load port */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* five parallel pinned loads — the x9..x13 corpse shape */
        const uint64x2_t v0 = load_vec(g + 0);
        const uint64x2_t v1 = load_vec(g + 2);
        const uint64x2_t v2 = load_vec(g + 4);
        const uint64x2_t v3 = load_vec(g + 6);
        const uint64x2_t v4 = load_vec(g + 8);

        /* ring-buffer store burst (stores stay intrinsics, rowmajor's
         * store_vec discipline) */
        vst1q_u64(slot + 0, v0);
        vst1q_u64(slot + 2, v1);
        vst1q_u64(slot + 4, v2);
        vst1q_u64(slot + 6, v3);
        vst1q_u64(slot + 8, v4);

        /* immediate read-back, alternating sweep order (even ascending,
         * odd descending — the rowmajor forward-progress element); asm
         * opacity needs no compiler fence */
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

        /* stage 1 — LSU face: spill the read-back and compare against golden */
        const uint64x2_t rb[5] = { r0, r1, r2, r3, r4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: pinned-load NEON random-block miscompare round=%zu slot=%zu ZERO capture",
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
                        report_fail_msg("%s: pinned-load NEON random-block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: pinned-load NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the pinned-form "
                                        "NEON load path)",
                                        test->id, round, s, (unsigned long)got,
                                        (unsigned long)golden[s]);
                }
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — rotating-ALU face (new): the ACTUAL read-back vectors
         * against the fresh second source, through the phase-selected
         * integer op; compared lane-exact against the scalar golden.
         * Stage 1 just matched the x's, so a mismatch here sits on the
         * integer ALU face. Results are double-stored back-to-back
         * (temp + results) for the rowmajor store-density element. */
        for (size_t k = 0; k < NBLOCK; ++k) {
            const uint64x2_t t = rot_op_vec(rb[k], load_vec(s2 + k * 2), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k * 2 + j]) {
                    report_fail_msg("%s: ROT-ALU miscompare round=%zu slot=%zu phase=%d (read-back x matched "
                                    "golden — corruption on the integer ALU face vaddq/veorq/vandq/vorrq) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, k * 2 + j, phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[k * 2 + j]);
                    return EXIT_FAILURE;
                }
            }
        }

        /* commit this round's golden into the history ring for future stale hunts */
        memcpy(&history[(round % KEEP_ROUNDS) * QWORDS], golden.data(), sizeof(golden));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int printk_neon_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_neon_vortex_intr, "printk-shaped vortex sentinel, rowmajor-family pinned-load encoding (converted 2026-12-02 per user escalation directive after the pure-intrinsics window soaked 6x1h zero-hit): every window load is the house load_vec pin — single ldr q instruction form PINNED, q register compiler-allocated, zero literal register numbers — with the hitting family's context grafted in full: dead load at loop top (asm-pinned, anti-DCE), rotating verified ALU face (read-back x fresh second source through vaddq/veorq/vandq/vorrq, phase=round%4, vs a pure-scalar #373 golden — the plain twin's FIRST compute face), back-to-back double store of results, alternating read-back sweep order; corpse shape and stage-1 triage (ZERO/STALE/GARBAGE) unchanged + new ROT-ALU arm")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_vortex_intr_init,
    .test_run = printk_neon_vortex_intr_run,
    .test_cleanup = printk_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
