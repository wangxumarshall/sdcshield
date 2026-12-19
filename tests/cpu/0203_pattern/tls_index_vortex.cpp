/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_index_vortex
 * @parblock
 * TLS-index load vortex sentinel (2026-12-01).
 *
 * Reverse-engineered from THIS machine's (0203) only repeatedly-
 * reproduced crash point: six user-space SIGSEGVs (2026-10-29/30)
 * all at RIP sdcshield+0xf7480 = AES RNG generateM128, all on
 * CPU 31, all in one load:
 *
 *     ldr w1, [tpidr_el0 + off]   // read TLS thread_num
 *
 * — memory held the correct value 31; the in-flight return was
 * garbage (0xd6528387 etc., present nowhere in memory), consumed
 * as an index -> dangling pointer -> SIGSEGV. This is the only
 * instruction pair on this machine with SIX independent corpse
 * confirmations, yet no existing test hammers its shape.
 *
 * Replicated here (asm-pinned):
 *   - C++ stores the round value into a __thread slot, then asm
 *     immediately reloads it via the crash-point shape:
 *         mrs x0, tpidr_el0 ; ldr w1, [x0, #off]
 *     (store-to-load back-to-back on the TLS block);
 *   - the loaded value is consumed AS AN INDEX (the victim's
 *     consumption pattern, same dependent-chain shape as the 0102
 *     champion find_busiest_group+0x140:
 *         ldr x20,[x10,x25,lsl #3] -> add -> ldr x23,[x27,#0x120]);
 *   - THE DETECTOR TRANSFORM: a bounding AND-mask pins the index
 *     inside the table, so a wrong value lands on the WRONG SLOT —
 *     whose self-describing tag (MAGIC_HI<<48|idx<<16|gen) decodes in
 *     the failure message — instead of on a dangling pointer. The
 *     same fault that killed the RNG as SIGSEGV surfaces here as a
 *     level-1 miscompare with full triage.
 *
 * Tag triage on miscompare (db_load_addr_capture discipline):
 *   tag decodes to idx-1          -> stale previous-index capture
 *   tag decodes to other valid idx-> wrong-value index capture
 *   read-back all-zero            -> zero capture (the RNG corpse
 *                                    showed high bits zeroed forms)
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr uint16_t MAGIC_HI = 0xb600;             /* bits [47:32] of the 10-29 corpse
                                                          * orphaned register value
                                                          * 0xe19e8740230ab600 — a 33-bit
                                                          * value cannot survive <<48, so
                                                          * the tag head is the surviving
                                                          * 16-bit residue, kept consistent
                                                          * between pattern and triage */
static constexpr uint32_t MAGIC32 = 0x31BAD0E5u;          /* TLS-slot fresh-fill marker */
static constexpr size_t   TLS_SLOTS = 4;
static constexpr size_t   TBL_ENTRIES = 64;                /* bounded index table */
static constexpr uint32_t TBL_MASK = TBL_ENTRIES - 1;

static __thread uint32_t tls_slot[TLS_SLOTS];

static inline uint64_t tbl_pattern(uint32_t idx, uint32_t gen)
{
    return ((uint64_t)MAGIC_HI << 48) | ((uint64_t)(idx & 0xffff) << 16) | (gen & 0xffff);
}

static int tls_index_vortex_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int tls_index_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
    /* per-thread table, self-describing entries; generation rotates so a
     * stale capture from a previous round decodes to an old gen */
    std::vector<uint64_t> tbl(TBL_ENTRIES);
    uint32_t gen = (uint32_t)(random64() >> 32);
    for (size_t i = 0; i < TBL_ENTRIES; ++i)
        tbl[i] = tbl_pattern((uint32_t)i, gen);

    /* the __thread block's offset from tpidr_el0 is link-time constant per TU;
     * compute it at run entry from the same compiler builtin the asm register
     * mirrors, and hand it to asm as an operand */
    uint64_t tp = (uint64_t)__builtin_thread_pointer();
    uint64_t tls_off = (uint64_t)((uintptr_t)&tls_slot[0] - (uintptr_t)tp);
    uint64_t *tp_tbl = tbl.data();

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        unsigned k = round % TLS_SLOTS;
        uint32_t want_idx = (uint32_t)(round * 2654435769u) & TBL_MASK;
        uint32_t want_gen = (gen + (uint32_t)round) & 0xffff;

        /* rotate the target slot's tag for this round (gen included) */
        tbl[want_idx] = tbl_pattern(want_idx, want_gen);

        /* fresh TLS value becomes the index — the RNG victim's own pattern.
         * off_k tracks k: the asm re-derives the address from tpidr_el0 + off_k,
         * mirroring the crash-point ldr shape for the slot THIS round wrote. */
        tls_slot[k] = want_idx;
        uint64_t off_k = tls_off + (uint64_t)k * sizeof(tls_slot[0]);

        uint64_t got;
        asm volatile(
            /* crash-point instruction pair (six corpse confirmations) */
            "mrs  x0, tpidr_el0\n\t"
            "ldr  w1, [x0, %[off]]\n\t"   /* base is the mrs result itself:
                                          * the crash-point datapath, not a
                                          * separately-passed register */
            /* detector transform: bounding mask — wrong value -> wrong slot, never a fault */
            "and  w2, w1, %w[mask]\n\t"
            /* dependent-chain indexed load (0102 champion shape) */
            "ldr  %x[got], [%x[tbl], x2, lsl #3]\n\t"
            : [got] "=r"(got)
            : [tp] "r"(tp), [off] "r"(off_k), [mask] "r"((uint64_t)TBL_MASK), [tbl] "r"(tp_tbl)
            : "x0", "w1", "w2", "memory");

        if (got != tbl_pattern(want_idx, want_gen)) {
            unsigned got_idx = (unsigned)((got >> 16) & 0xffff);
            uint32_t got_gen = (uint32_t)(got & 0xffff);
            if (got == 0)
                report_fail_msg("%s: TLS-index miscompare round=%zu ZERO capture",
                                test->id, round);
            else if ((got >> 48) != MAGIC_HI)
                report_fail_msg("%s: TLS-index miscompare round=%zu got=0x%016lx want=0x%016lx "
                                "— non-tag garbage (in-flight raw corruption on the crash-point load)",
                                test->id, round, (unsigned long)got,
                                (unsigned long)tbl_pattern(want_idx, want_gen));
            else
                report_fail_msg("%s: TLS-index miscompare round=%zu got-tag decodes idx=%u gen=%u "
                                "(stale: prev-round capture; idx-1=%u) want idx=%u gen=%u — "
                                "wrong-value/stale index capture on ldr w1,[tpidr+off]",
                                test->id, round, got_idx, got_gen,
                                (unsigned)((want_idx + TBL_ENTRIES - 1) & TBL_MASK),
                                want_idx, want_gen);
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int tls_index_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_index_vortex, "TLS-index load vortex (0203 panic reverse-engineering): the machine's six-SIGSEGV crash-point pair mrs tpidr_el0 + ldr w1,[tpidr+off] (AES RNG generateM128, CPU 31) asm-pinned back-to-back with a store, loaded value consumed as an index (dependent-chain shape of the 0102 champion find_busiest_group+0x140) but bounding-masked so corruption lands on a self-describing wrong slot — level-1 miscompare with stale/zero/wrong-value triage, never a dangling-pointer SIGSEGV")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_index_vortex_init,
    .test_run = tls_index_vortex_run,
    .test_cleanup = tls_index_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
