/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_vortex_intr
 * @parblock
 * TLS C++-built (compiler-encoded) NEON random-block vortex sentinel
 * (2026-12-02, user directive: load windows in C++, no fixed
 * inline-assembly windows, no fixed registers).
 *
 * Intrinsics twin of tls_neon_vortex (same panic lineage, see that
 * test's header): the machine's only repeatedly-reproduced crash point —
 * six user-space SIGSEGVs (2026-10-29/30) all at RIP sdcshield+0xf7480 =
 * AES RNG generateM128, all on CPU 31, all in
 *
 *     ldr w1, [tpidr_el0 + off]   // read TLS thread_num
 *
 * — which was COMPILER-GENERATED code. This twin therefore lets the
 * compiler generate the TLS access itself: the run loop references the
 * 16B-aligned __thread array elements DIRECTLY (no precomputed slot
 * pointer — a hoisted pointer would turn the TLS access into plain
 * pointer arithmetic and lose the tpidr-based addressing), so GCC emits
 * its natural local-exec TLS sequence (mrs tpidr_el0 + offset load —
 * the exact crash-point addressing class, now in the compiler's own
 * encoding, recorded as an observation at verification). ZERO
 * hand-written window instructions, ZERO pinned registers; per the
 * house 2026-11-25 paradigm note (ldp_stp_cpy_p08_intr), this is the
 * field-relevant arm of the encoding-discrimination pair, the asm twin
 * stays the research arm.
 *
 * One compiler hazard needs the house-sanctioned single empty asm line
 * (anti-forwarding pin, the anti-DCE pin class of ldp_stp_cpy_p08_intr):
 * the C++ store into the TLS slot and the immediate read-back hit the
 * SAME block, which plain C++ lets the compiler forward at compile time
 * (eliding the loads under test). ONE `asm volatile ("" ::: "memory")`
 * — zero instructions, zero registers — forces a real store and real
 * loads. No other asm exists in this file.
 *
 * Everything else is identical machinery to the asm twin: PURE RANDOM
 * 32-byte blocks, an independently-held golden, and content triage
 * (ZERO / STALE — matches the previous round's block, a lost TLS store
 * or aged read / GARBAGE). In-flight corruption surfaces as a level-1
 * miscompare, never as a dangling-pointer SIGSEGV.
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

static constexpr size_t TLS_QWORDS = 4;   /* 32B = one NEON q pair (2 x 128-bit) */

/* 16B-aligned so the NEON loads are naturally aligned; referenced DIRECTLY
 * inside the run loop (never through a hoisted pointer) so the compiler
 * emits its natural TLS addressing (tpidr-based) instead of precomputed
 * pointer arithmetic */
static __thread uint64_t tls_neon[TLS_QWORDS] __attribute__((aligned(16)));

static int tls_neon_vortex_intr_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int tls_neon_vortex_intr_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    std::vector<uint64_t> golden(TLS_QWORDS);
    std::vector<uint64_t> prev(TLS_QWORDS);   /* previous round's block — stale triage */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 32B pure-random block: write the TLS block + keep an
         * independent golden copy + keep last round's block for stale triage */
        uint64_t cur[TLS_QWORDS];
        for (size_t s = 0; s < TLS_QWORDS; ++s)
            cur[s] = random64();
        memcpy(tls_neon, cur, sizeof(cur));
        memcpy(golden.data(), cur, sizeof(cur));

        /* the ONE empty asm line (house anti-forwarding pin class): zero
         * instructions, zero registers — pure compiler fence so the
         * read-back below cannot be compile-time-forwarded from the store
         * above. Without it the loads under test would be elided. */
        asm volatile ("" ::: "memory");

        /* C++-built read-back: DIRECT __thread array references — the
         * compiler generates the TLS addressing (its natural encoding,
         * e.g. mrs tpidr_el0 + offset loads; recorded as observation) */
        const uint64x2_t r0 = vld1q_u64(&tls_neon[0]);
        const uint64x2_t r1 = vld1q_u64(&tls_neon[2]);

        const uint64x2_t rb[2] = { r0, r1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: C++-built TLS NEON random-block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: C++-built TLS NEON random-block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: C++-built TLS NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-built "
                                    "crash-point TLS load)",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }
        memcpy(prev.data(), cur, sizeof(cur));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int tls_neon_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_neon_vortex_intr, "C++-built (compiler-encoded) TLS NEON random-block vortex (intrinsics twin of tls_neon_vortex, house 2026-11-25 paradigm: the six-SIGSEGV crash point was compiler-generated code, so the window is compiler-generated too): the 16B-aligned __thread block referenced DIRECTLY in the loop so GCC emits its natural tpidr-based TLS addressing, a 32-byte PURE-RANDOM block stored and immediately read back over the compiler-chosen NEON encoding — ZERO hand-written window instructions and ZERO pinned registers (one empty asm compiler-fence line, zero instructions, keeps the read-back loads from being compile-time-forwarded) — in-flight corruption surfaces as a level-1 miscompare with ZERO / STALE / GARBAGE triage, never as a dangling-pointer SIGSEGV; the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_vortex_intr_init,
    .test_run = tls_neon_vortex_intr_run,
    .test_cleanup = tls_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
