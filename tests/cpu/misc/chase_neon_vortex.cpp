/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_vortex
 * @parblock
 * Dependent-chain NEON random-cargo vortex sentinel (2026-12-01).
 *
 * NEON random-data twin of the 0102 champion dependent-chain load
 * (the 46/51 champion there; THIS machine's 10-30 20:57 panic is the
 * same shape, find_busiest_group+0x140 lineage):
 *
 *     ldr  x20, [x10, x25, lsl #3]   // leg 1: table lookup -> offset
 *     add  x27, x1, x20              // leg 2: base + offset = address
 *     ldr  x23, [x27, #0x120]        // leg 3: fetch from composed address
 *
 * The 10-30 corpse died on leg 3 dereferencing a bit48-flipped ghost
 * address (0x1000000000000, ESR=0x96000004 level0) — but the poisoned
 * link was the offset delivered by leg 1: a bad value travelling two
 * dependent hops before exploding. The chain is the textbook
 * dependent-chain shape: a later instruction's ADDRESS is computed
 * from an earlier load's RESULT.
 *
 * This twin keeps the three-leg chain verbatim (asm-pinned) and swaps
 * the payload: the cargo fetched on leg 3 is a 128-bit PURE-RANDOM
 * block travelling the NEON path (ldr q) instead of the GPR one.
 * Motivation (profile report 0203 §3): every qualified event on this
 * machine sits on the GPR load-return path — whether the NEON/FP
 * datapath is bitten too is UNEXPLORED territory. Both verdicts carry
 * information: a NEON hit widens the lesion map; long zero hits while
 * the GPR twins fire pins the lesion to GPR.
 *
 * THE DETECTOR TRANSFORM (same discipline as tls_index_vortex): a
 * bounding AND mask pins the leg-1 offset inside the cargo table
 * (offsets are slot-aligned, so the mask preserves every legal offset
 * and folds any garbage offset onto a LEGAL WRONG SLOT) — a wrong
 * value lands on a wrong slot whose cargo mismatches the golden and
 * is LOCATED by matching the read-back against the shadow copy of
 * all 64 slots (wrong-slot decodes with the slot number; pure-random
 * data needs no embedded tag). The same fault that killed the
 * scheduler as a ghost-address panic surfaces here as a level-1
 * miscompare with triage.
 *
 * Triage on miscompare:
 *   read-back matches another slot's shadow   -> WRONG-SLOT capture
 *   read-back all-zero                        -> ZERO capture
 *   otherwise                                 -> GARBAGE (in-flight raw
 *                                                corruption on leg 3's
 *                                                NEON load)
 *
 * Known boundary, stated honestly: a corruption striking leg 2's
 * ADD result (after the mask) escapes the bounding transform and
 * dereferences a wild address — that fault mode is a crash, not a
 * miscompare, exactly as it was for its victims; the mask covers the
 * leg-1 delivery, which is where the 10-30 evidence points.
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

static int chase_neon_vortex_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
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

    /* shadow copy of every slot's current cargo — pure random, kept so a
     * wrong-slot capture can be LOCATED without embedding any tag in the
     * data itself */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    uint64_t golden[2];
    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh random index and fresh random cargo for the target slot */
        uint64_t want_idx = random64() % SLOTS;
        golden[0] = random64();
        golden[1] = random64();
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
            /* leg 3: fetch the cargo over the NEON datapath (128-bit) */
            "ldr  %q[got], [x27, #0x120]\n\t"
            : [got] "=w"(got_v)
            : [tbl] "r"(tp_tbl), [idx] "r"(want_idx),
              [mask] "r"(OFFSET_MASK), [base] "r"(base)
            : "x20", "x27", "memory");

        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: dependent-chain NEON cargo miscompare round=%zu slot=%zu "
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
                    report_fail_msg("%s: dependent-chain NEON cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: dependent-chain NEON cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int chase_neon_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(chase_neon_vortex, "dependent-chain NEON cargo vortex (0203 panic reverse-engineering, NEON twin of the 0102 champion chain): the three-leg chain ldr x20,[tbl,idx,lsl#3] -> add x27,base,x20 -> ldr q,[x27,#0x120] asm-pinned (the find_busiest_group+0x140 / 10-30-panic shape), leg-1 offset bounding-masked so garbage folds onto a legal wrong slot, leg 3 fetching a 128-bit PURE-RANDOM cargo over the NEON datapath — in-flight corruption surfaces as a level-1 miscompare with WRONG-SLOT / ZERO / GARBAGE triage (wrong slot located by all-slots shadow match), never as a ghost-address panic")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_vortex_init,
    .test_run = chase_neon_vortex_run,
    .test_cleanup = chase_neon_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
