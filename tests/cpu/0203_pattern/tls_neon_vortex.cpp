/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_vortex
 * @parblock
 * TLS NEON random-block vortex sentinel (2026-12-01).
 *
 * NEON random-data twin of tls_index_vortex (same panic lineage, see
 * that test's header): the machine's only repeatedly-reproduced crash
 * point — six user-space SIGSEGVs (2026-10-29/30) all at RIP
 * sdcshield+0xf7480 = AES RNG generateM128, all on CPU 31, all in one
 * load:
 *
 *     ldr w1, [tpidr_el0 + off]   // read TLS thread_num
 *
 * — memory held the correct value 31; the in-flight return was garbage
 * (0xd6528387 etc., present nowhere in memory), consumed as an index,
 * dangling pointer, SIGSEGV.
 *
 * This twin keeps the crash-point ADDRESSING (the load's base is the
 * mrs tpidr_el0 result itself, not a separately-passed register) and
 * swaps the datapath: the TLS block carries PURE RANDOM 128-bit data
 * and the load travels the NEON path (ldp q) instead of the GPR one.
 * Motivation (profile report 0203 §3): every qualified event on this
 * machine sits on the GPR load-return path — whether the NEON/FP
 * datapath is bitten too is UNEXPLORED territory. Both verdicts carry
 * information: a NEON hit widens the lesion map; long zero hits while
 * the GPR twins fire pins the lesion to GPR.
 *
 * Load-shape replicated here (asm-pinned, C++ cannot guarantee it):
 *   - C++ stores a fresh 32-byte random block into a 16B-aligned
 *     __thread slot, then asm immediately reloads it via the
 *     crash-point shape widened to NEON:
 *         mrs x0, tpidr_el0 ; ldr q,[x0,off] ; ldr q,[x0,off+16]
 *     (store-to-load back-to-back on the TLS block; two register-
 *     offset LDRs because LDP has no register-offset form and the
 *     crash point is a single-LDR shape);
 *   - the read-back is compared against an independently-held golden
 *     copy — data-plane exit: in-flight corruption surfaces as a
 *     miscompare (level-1 SDC), never as a dangling-pointer SIGSEGV.
 *
 * Data is PURE random (random64()-filled), no self-describing tag —
 * the GPR twin's tag decodes are traded for randomness per the test
 * spec. Triage therefore classifies by content: ZERO capture (all
 * zero), STALE capture (matches the previous round's block — a lost
 * TLS store or an aged read), GARBAGE (matches nothing — in-flight
 * raw corruption on the crash-point NEON load).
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

static constexpr size_t TLS_QWORDS = 4;   /* 32B = one ldp q pair (2 x 128-bit) */

/* 16B-aligned so the NEON loads are naturally aligned (function is
 * alignment-agnostic on this kernel — SCTLR A=0 — but the crash-point
 * shape deserves the canonical geometry) */
static __thread uint64_t tls_neon[TLS_QWORDS] __attribute__((aligned(16)));

static int tls_neon_vortex_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int tls_neon_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
    std::vector<uint64_t> golden(TLS_QWORDS);
    std::vector<uint64_t> prev(TLS_QWORDS);   /* previous round's block — stale triage */
    uint64_t *tp_slot = &tls_neon[0];

    /* the __thread block's offset from tpidr_el0 is link-time constant per TU;
     * compute it at run entry from the same compiler builtin the asm register
     * mirrors, and hand it to asm as an operand */
    uint64_t tp = (uint64_t)__builtin_thread_pointer();
    uint64_t tls_off = (uint64_t)((uintptr_t)tp_slot - (uintptr_t)tp);

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 32B pure-random block: write TLS + keep an independent golden
         * copy + keep last round's block for stale triage */
        uint64_t cur[TLS_QWORDS];
        for (size_t s = 0; s < TLS_QWORDS; ++s)
            cur[s] = random64();
        memcpy(tp_slot, cur, sizeof(cur));
        memcpy(golden.data(), cur, sizeof(cur));

        uint64x2_t v0, v1;
        asm volatile(
            /* crash-point instruction pair (six corpse confirmations), base
             * = the mrs result itself — the crash-point datapath, not a
             * separately-passed register — widened to the NEON path.
             * Two LDR (register-offset) loads: LDP has no register-offset
             * addressing form, and the crash point is a single LDR shape */
            "mrs  x0, tpidr_el0\n\t"
            "ldr  %q[a], [x0, %[off]]\n\t"
            "ldr  %q[b], [x0, %[off2]]\n\t"
            : [a] "=w"(v0), [b] "=w"(v1)
            : [tp] "r"(tp), [off] "r"(tls_off), [off2] "r"(tls_off + 16)
            : "x0", "memory");

        const uint64x2_t rb[2] = { v0, v1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: TLS NEON random-block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: TLS NEON random-block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: TLS NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the crash-point "
                                    "NEON load mrs tpidr_el0 + ldp q,[x0,off])",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }
        memcpy(prev.data(), cur, sizeof(cur));
        ++round;
    }
    return EXIT_SUCCESS;
}

static int tls_neon_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_neon_vortex, "TLS NEON random-block vortex (0203 panic reverse-engineering, NEON twin of tls_index_vortex): the machine's six-SIGSEGV crash-point pair mrs tpidr_el0 + load from [tpidr+off] (AES RNG generateM128, CPU 31) asm-pinned back-to-back with a C++ store, the TLS block carrying a 32-byte PURE-RANDOM 128-bit-pair read back over the NEON datapath (ldp q) — in-flight corruption surfaces as a level-1 miscompare with ZERO / STALE / GARBAGE triage, never as a dangling-pointer SIGSEGV")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_vortex_init,
    .test_run = tls_neon_vortex_run,
    .test_cleanup = tls_neon_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
