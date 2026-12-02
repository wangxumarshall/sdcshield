/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_vortex_intr
 * @parblock
 * Dependent-chain C++-built (compiler-encoded) NEON random-cargo vortex
 * sentinel (2026-12-02, user directive: load windows in C++, no fixed
 * inline-assembly windows, no fixed registers).
 *
 * Intrinsics twin of chase_neon_vortex (same panic lineage, see that
 * test's header): the 0102 champion dependent-chain load (46/51 champion
 * there; THIS machine's 10-30 20:57 panic is the same shape,
 * find_busiest_group+0x140 lineage) — the textbook shape where a later
 * load's ADDRESS is computed from an earlier load's RESULT:
 *
 *     ldr  x20, [x10, x25, lsl #3]   // leg 1: table lookup -> offset
 *     add  x27, x1, x20              // leg 2: base + offset = address
 *     ldr  x23, [x27, #0x120]        // leg 3: fetch from composed address
 *
 * — and that scheduler code was COMPILER-GENERATED. This twin expresses
 * the chain as PLAIN C++: `tbl[idx]` load, bounding mask, pointer
 * arithmetic, `vld1q_u64` cargo fetch. ZERO hand-written window
 * instructions, ZERO pinned registers; the compiler freely encodes
 * (register allocation, addressing forms, scheduling — whatever GCC
 * chooses). The dependency is SEMANTIC (the cargo address is computed
 * from the table load's result), so the compiler must keep it; per the
 * house 2026-11-25 paradigm note (ldp_stp_cpy_p08_intr) this is the
 * field-relevant arm of the encoding-discrimination pair, the asm twin
 * stays the research arm.
 *
 * No anti-forwarding fence is needed here (unique among the _intr
 * twins): the read-back load's address is data-dependent on the leg-1
 * load result (runtime data the compiler cannot resolve), so
 * compile-time store-to-load forwarding is impossible by construction —
 * the loads under test cannot be elided. This file contains NO asm at
 * all.
 *
 * The detector transform is kept (bounding AND mask pins the leg-1
 * offset inside the cargo table — legal offsets preserved, garbage
 * folded onto a LEGAL WRONG SLOT), so the same fault that killed the
 * scheduler as a ghost-address panic surfaces here as a level-1
 * miscompare located by the all-slots shadow match (WRONG-SLOT / ZERO /
 * GARBAGE triage, pure-random data needs no embedded tag).
 *
 * Known boundary (inherited, stated honestly): a corruption striking
 * leg 2's composed address after the mask escapes the bounding
 * transform and dereferences a wild address — that fault mode is a
 * crash, exactly as it was for its victims.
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

static int chase_neon_vortex_intr_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_vortex_intr_run(struct test *test, int cpu)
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

        /* C++-built three-leg dependent chain, compiler-encoded end to end:
         * leg 1 (table lookup), detector transform (bounding mask),
         * leg 2 (pointer arithmetic), leg 3 (NEON cargo fetch). The leg-3
         * address depends on the leg-1 load result — semantic dependency
         * the compiler must keep, compile-time forwarding impossible. */
        const uint64_t off = tbl[want_idx] & OFFSET_MASK;            /* legs 1 + mask */
        const uint64_t *slotp = base + (off + CARGO_OFF) / 8;        /* leg 2 */
        const uint64x2_t got_v = vld1q_u64(slotp);                   /* leg 3 */

        uint64_t back[2];
        memcpy(back, &got_v, sizeof(back));
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: C++-built dependent-chain NEON cargo miscompare round=%zu slot=%zu "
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
                    report_fail_msg("%s: C++-built dependent-chain NEON cargo miscompare round=%zu "
                                    "WRONG-SLOT capture (got matches slot=%ld cargo; want slot=%zu) "
                                    "— folded leg-1 offset (masked garbage) "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: C++-built dependent-chain NEON cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the compiler-built leg-3 NEON load)",
                                    test->id, round, (size_t)want_idx,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(chase_neon_vortex_intr, "C++-built (compiler-encoded) dependent-chain NEON cargo vortex (intrinsics twin of chase_neon_vortex, house 2026-11-25 paradigm: the champion scheduler chain was compiler-generated code): tbl[idx] load -> bounding-mask -> pointer arithmetic -> vld1q_u64 cargo fetch expressed as PLAIN C++ with a semantic leg-1-to-leg-3 address dependency the compiler must keep — ZERO hand-written window instructions, ZERO pinned registers, and NO asm at all (the data-dependent load address makes compile-time forwarding impossible by construction) — leg-1 garbage folded onto a legal wrong slot and LOCATED by the all-slots shadow match (WRONG-SLOT / ZERO / GARBAGE triage); the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_vortex_intr_init,
    .test_run = chase_neon_vortex_intr_run,
    .test_cleanup = chase_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
