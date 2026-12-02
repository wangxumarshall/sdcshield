/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_vortex_intr
 * @parblock
 * printk-shaped C++-built (compiler-encoded) NEON random-block vortex
 * sentinel (2026-12-02, user directive: load windows in C++, no fixed
 * inline-assembly windows, no fixed registers).
 *
 * Intrinsics twin of printk_neon_vortex (same panic lineage, see that
 * test's header): the 2026-10-29 vprintk_emit+0x2d8 corpse shape — five
 * parallel registers of an 80-byte random block, stored as a masked-ring
 * burst, immediately read back — expressed as PLAIN C++ (vld1q_u64 /
 * vst1q_u64) with ZERO hand-written window instructions and ZERO pinned
 * registers: the compiler freely chooses encodings, pairing, addressing
 * modes and scheduling (per the house 2026-11-25 paradigm note in
 * ldp_stp_cpy_p08_intr: "the field-relevant face of SDC detection is
 * compiler-generated code; hand-frozen encodings are the research arm,
 * not the detection default" — every qualified 0203 victim was
 * compiler-generated code). The asm twin stays as the research arm of
 * the encoding-discrimination pair; this file is the field-relevant arm.
 *
 * One compiler hazard needs the house-sanctioned single empty asm line
 * (an anti-forwarding pin, exactly the anti-DCE pin class of
 * ldp_stp_cpy_p08_intr): the store burst and the immediate read-back hit
 * the SAME ring slot, which plain C++ lets the compiler forward at
 * compile time (eliding the read-back loads — the very loads under
 * test). ONE `asm volatile ("" ::: "memory")` — zero instructions, zero
 * registers — forces real stores and real loads. No other asm exists in
 * this file.
 *
 * Everything else is identical machinery to the asm twin: PURE RANDOM
 * 80-byte blocks, an independently-held golden, masked 64KB private
 * ring, and content triage (ZERO / STALE via the KEEP_ROUNDS golden
 * history hunt / GARBAGE). In-flight corruption surfaces as a level-1
 * miscompare, never as a pointer deref.
 *
 * Construction note: the burst + read-back + per-element compare is not
 * a monotone copy loop, so it is structurally immune to the
 * memcpy-idiom fold the fmov _intr twins had to dodge; the emitted
 * encoding is an OBSERVATION recorded at verification (ledger, not
 * gate) — the GATE is that the read-back loads actually exist in the
 * binary and the ring stores are real.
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
    std::vector<uint64_t> history(KEEP_ROUNDS * QWORDS);  /* stale-triage: golden blocks of the last rounds */
    uint64_t *rp = ring.data();
    uint64_t wptr = random64() & RING_MASK & ~7ULL;      /* random phase, 8B-aligned */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* fresh 80B pure-random "message" + independent golden copy */
        for (size_t s = 0; s < QWORDS; ++s)
            golden[s] = random64();

        uint64_t w = wptr;
        w = (w + 8) & RING_MASK;                          /* advance + mask wrap; stays 8B-aligned:
                                                          * RING_MASK+1 = 64K = 8 * 8192 */
        w &= ~7ULL;
        wptr = w;
        uint64_t *slot = rp + (w / 8);
        const uint64_t *g = golden.data();

        /* C++-built five-vector window: compiler-chosen encodings for the
         * parallel block load, the masked-ring store burst, and the
         * back-to-back read-back. No pinned instructions, no pinned
         * registers. */
        const uint64x2_t v0 = vld1q_u64(g + 0);
        const uint64x2_t v1 = vld1q_u64(g + 2);
        const uint64x2_t v2 = vld1q_u64(g + 4);
        const uint64x2_t v3 = vld1q_u64(g + 6);
        const uint64x2_t v4 = vld1q_u64(g + 8);
        vst1q_u64(slot + 0, v0);
        vst1q_u64(slot + 2, v1);
        vst1q_u64(slot + 4, v2);
        vst1q_u64(slot + 6, v3);
        vst1q_u64(slot + 8, v4);

        /* the ONE empty asm line (house anti-DCE/anti-forwarding pin class):
         * zero instructions, zero registers — pure compiler fence so the
         * read-back below cannot be compile-time-forwarded from the stores
         * above. Without it the loads under test would be elided. */
        asm volatile ("" ::: "memory");

        const uint64x2_t r0 = vld1q_u64(slot + 0);
        const uint64x2_t r1 = vld1q_u64(slot + 2);
        const uint64x2_t r2 = vld1q_u64(slot + 4);
        const uint64x2_t r3 = vld1q_u64(slot + 6);
        const uint64x2_t r4 = vld1q_u64(slot + 8);

        /* spill the read-back and compare against the golden */
        const uint64x2_t rb[5] = { r0, r1, r2, r3, r4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: C++-built NEON random-block miscompare round=%zu slot=%zu ZERO capture",
                                     test->id, round, s);
                } else {
                    /* stale hunt: match the mismatching read-back against the golden
                     * slots of the last KEEP_ROUNDS rounds. Round x lives at
                     * history[x % KEEP_ROUNDS]; r counts back from the newest. */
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
                        report_fail_msg("%s: C++-built NEON random-block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: C++-built NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-built "
                                        "NEON load path)",
                                        test->id, round, s, (unsigned long)got,
                                        (unsigned long)golden[s]);
                }
                return EXIT_FAILURE;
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

DECLARE_TEST(printk_neon_vortex_intr, "C++-built (compiler-encoded) printk-shaped NEON random-block vortex (intrinsics twin of printk_neon_vortex, house 2026-11-25 paradigm: compiler-generated code is the field-relevant SDC face): five vld1q_u64 16-byte random vectors loaded in parallel, stored as a masked-ring vst1q burst, immediately read back — ZERO hand-written window instructions and ZERO pinned registers, the compiler freely encodes (one empty asm compiler-fence line, zero instructions, keeps the read-back loads from being compile-time-forwarded); PURE-RANDOM data triaged ZERO / STALE / GARBAGE against an independent golden — the field-relevant arm of the encoding-discrimination pair")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_vortex_intr_init,
    .test_run = printk_neon_vortex_intr_run,
    .test_cleanup = printk_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
