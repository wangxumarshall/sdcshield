/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_neon_vortex
 * @parblock
 * printk-shaped NEON random-block vortex sentinel (2026-12-01).
 *
 * NEON random-data twin of printk_text_vortex (same panic lineage, see
 * that test's header): the 2026-10-29 18:22 panic (CPU 31, Comm=
 * systemd-journal) died in vprintk_emit+0x2d8 with corpse registers
 * x9..x13 holding CONSECUTIVE 8-byte chunks of the watchdog message
 * text — a five-register parallel block move, mid-flight when the
 * core-31 load-return-path corruption struck.
 *
 * This twin keeps the corpse instruction SHAPE and swaps the datapath:
 * the block is FIVE NEON (128-bit) registers of PURE RANDOM data and
 * the loads/stores travel the NEON load-store path (ldp q/stp q/ldr q/
 * str q) instead of the GPR one. Motivation (profile report 0203 §3):
 * every qualified event on this machine sits on the GPR load-return
 * path — whether the NEON/FP datapath is bitten too is UNEXPLORED
 * territory (0102's CPU179 had an independent store-data-register
 * lineage as precedent that one core can bite more than one plane).
 * Both verdicts carry information: a NEON hit widens the lesion map;
 * long zero hits while the GPR twins fire pins the lesion to GPR.
 *
 * Load-shape replicated here (asm-pinned, C++ cannot guarantee it):
 *   - five 128-bit NEON registers loaded in parallel from an 80-byte
 *     random block (ldp q/ldp q/ldr q — the x9..x13 five-register
 *     shape, widened 8B->16B per register);
 *   - stored as a five-register burst into a private ring at a masked
 *     advancing write pointer (add + and-mask wrap — the corpse x5
 *     ring geometry);
 *   - immediately loaded all five back (store-to-load back-to-back);
 *   - every loaded value compared against an independently-held
 *     golden copy of the random block — data-plane exit: in-flight
 *     corruption surfaces as a miscompare (level-1 SDC), never as a
 *     pointer deref (level-2 SIGSEGV). 0102 loop precedent.
 *
 * Data is PURE random (random64()-filled), no self-describing tag —
 * the GPR twin's tag decodes are traded for randomness per the test
 * spec. Triage therefore classifies by content: ZERO capture (all
 * zero), STALE capture (matches a golden slot of one of the last
 * KEEP_ROUNDS rounds — a lost store leaves an older block in the
 * ring), GARBAGE (matches nothing — in-flight raw corruption).
 *
 * Register-number fidelity note: the GPR twin pins the literal corpse
 * registers x9..x13; this twin uses "=w" operands so the compiler
 * allocates v-registers — the INSTRUCTION shape (parallel five-block
 * load / masked ring burst / back-to-back read-back) is the pinned
 * part, the register numbers are not (there is no NEON corpse on this
 * machine to be literal about).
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

static int printk_neon_vortex_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int printk_neon_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
    /* +128B padding beyond the wrap window: w may reach RING_MASK-8 and the
     * 80B store burst spans [w, w+80] — the pad keeps every burst in-allocation
     * (the wrap mask itself stays the pure corpse shape; the GPR twin needed
     * only +64B for its 40B burst) */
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

        /* five NEON registers as "=w" locals; the compiler allocates v-regs,
         * the asm window pins the corpse load/ring/read-back shape */
        uint64x2_t v0, v1, v2, v3, v4;
        const uint64_t *g = golden.data();
        asm volatile(
            /* five-register parallel random-block load — the x9..x13 shape, widened to 128-bit */
            "ldp  %q[a], %q[b], [%[g], #0]\n\t"
            "ldp  %q[c], %q[d], [%[g], #32]\n\t"
            "ldr  %q[e],       [%[g], #64]\n\t"
            /* ring-buffer store burst: write pointer freshly composed then
             * immediately consumed (the corpse add-composed ring pointer) */
            "add  x20, %[rp], %[w]\n\t"
            "stp  %q[a], %q[b], [x20]\n\t"
            "stp  %q[c], %q[d], [x20, #32]\n\t"
            "str  %q[e],       [x20, #64]\n\t"
            /* immediate read-back — store-to-load back-to-back window */
            "ldp  %q[a], %q[b], [x20]\n\t"
            "ldp  %q[c], %q[d], [x20, #32]\n\t"
            "ldr  %q[e],       [x20, #64]\n\t"
            : [a] "=w"(v0), [b] "=w"(v1), [c] "=w"(v2), [d] "=w"(v3), [e] "=w"(v4)
            : [g] "r"(g), [rp] "r"(rp), [w] "r"(w)
            : "x20", "memory");

        wptr = w;

        /* spill the read-back NEON registers and compare against the golden */
        const uint64x2_t rb[5] = { v0, v1, v2, v3, v4 };
        uint64_t back[QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0) {
                    report_fail_msg("%s: NEON random-block miscompare round=%zu slot=%zu ZERO capture",
                                     test->id, round, s);
                } else {
                    /* stale hunt: match the mismatching read-back against the golden
                     * slots of the last KEEP_ROUNDS rounds — a lost store leaves an
                     * older block sitting in the ring slot. Round x lives at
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
                        report_fail_msg("%s: NEON random-block miscompare round=%zu slot=%zu STALE capture "
                                        "(got matches round=%ld slot=%zu golden — lost/aged ring content) "
                                        "got=0x%016lx want=0x%016lx",
                                        test->id, round, s, stale_round, stale_slot,
                                        (unsigned long)got, (unsigned long)golden[s]);
                    else
                        report_fail_msg("%s: NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw corruption on the NEON datapath)",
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
}

static int printk_neon_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_neon_vortex, "printk-shaped NEON random-block vortex (0203 panic reverse-engineering, NEON twin of printk_text_vortex): five 128-bit NEON registers loaded in parallel with an 80-byte PURE-RANDOM block (ldp q/ldp q/ldr q — the vprintk_emit+0x2d8 x9..x13 corpse shape widened to the NEON datapath) into a masked private ring with immediate read-back; every loaded value compared against an independent golden — in-flight corruption on the NEON load-store path surfaces as miscompare, never as a pointer deref; pure-random data triaged as ZERO / STALE (lost store leaves an older block) / GARBAGE")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_neon_vortex_init,
    .test_run = printk_neon_vortex_run,
    .test_cleanup = printk_neon_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
