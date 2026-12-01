/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b printk_text_vortex
 * @parblock
 * printk-shaped text-block vortex sentinel (2026-12-01).
 *
 * Reverse-engineered from THIS machine's (0203) panic first-stage
 * evidence, applying the 0102 panic->payload loop. Target scene:
 * the 2026-10-29 18:22 panic (CPU 31, Comm=systemd-journal), where
 * vprintk_emit+0x2d8 died formatting the watchdog soft-lockup report.
 * The corpse registers are the instruction-shape fingerprint:
 *
 *   x9 -x13  held CONSECUTIVE 8-byte chunks of the message text
 *            itself ("...s stuck for 22s![migration/101..." decoded
 *            little-endian) — a GPR multi-register parallel text
 *            block move, mid-flight when corruption struck;
 *   x5       = 0x00ffffffffffffff — the ring/wrap mask of the
 *            printk log-buffer geometry;
 *   x19/x6/x3= same ring-buffer pointer, loaded thrice;
 *   WnR=1 write to read-only @ ffff3814af... (log buffer region)
 *            plus NULL+0xc reads — base-pointer+small-offset member
 *            consumption, the shape the bad values landed on.
 *
 * Load-shape replicated here (asm-pinned, C++ cannot guarantee it):
 *   - FIVE GPR registers loaded in parallel with a 40-byte text block
 *     (ldp/ldp/ldr — the x9..x13 shape);
 *   - store all five into a private ring at a masked advancing write
 *     pointer (add + and-mask wrap — the x5 shape);
 *   - immediately load all five back (store-to-load back-to-back);
 *   - every loaded value is routed into a compare against an
 *     independently-computed golden — data-plane exit: an in-flight
 *     corruption surfaces as a miscompare (level-1 SDC), never as a
 *     pointer deref (level-2 SIGSEGV). 0102 loop precedent.
 *
 * Self-describing tags: every 8-byte block = MAGIC_HI<<48 |
 * (round&0xffffff)<<24 | slot<<16 | salt&0xffff, so a mismatching
 * read-back decodes directly to the round/slot the load actually
 * visited (wrong-value vs stale-capture vs zero-capture triage,
 * same discipline as db_load_addr_capture).
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr uint16_t MAGIC_HI = 0x8740;             /* bits [31:16] of the 10-29 corpse
                                                          * orphaned register value
                                                          * 0xe19e8740230ab600 — a 33-bit
                                                          * value cannot survive <<48, so
                                                          * the tag head is the surviving
                                                          * 16-bit residue, kept consistent
                                                          * between pattern and triage */
static constexpr size_t   NBLOCK = 5;                  /* x9..x13 five-register shape */
static constexpr size_t   RING_BYTES = 64 * 1024;       /* L1-resident private ring */
static constexpr size_t   RING_MASK  = RING_BYTES - 1;  /* 0x00ffffffffffffff-shape AND wrap */

static inline uint64_t block_pattern(uint32_t round, unsigned slot, uint32_t salt)
{
    return ((uint64_t)MAGIC_HI << 48) |
           ((uint64_t)(round & 0xffffff) << 24) |
           ((uint64_t)slot << 16) |
           (salt & 0xffff);
}

static int printk_text_vortex_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int printk_text_vortex_run(struct test *test, int cpu)
{
    (void)cpu;
    /* +64B padding beyond the wrap window: w may reach RING_MASK-8 and the
     * store burst spans [w, w+32] — the pad keeps every burst in-allocation
     * (the wrap mask itself stays the pure 0xffff corpse shape) */
    std::vector<uint64_t> ring(RING_BYTES / 8 + 8, 0xA5A5A5A5A5A5A5A5ULL);
    std::vector<uint64_t> golden(NBLOCK);
    uint64_t *rp = ring.data();
    uint32_t salt_base = (uint32_t)(random64() >> 32);
    uint64_t wptr = (uint64_t)(random64() & RING_MASK & ~7ULL);   /* random phase, 8B-aligned */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        uint32_t round32 = (uint32_t)round;
        /* fill this round's 40-byte "message" and its golden independently */
        for (unsigned s = 0; s < NBLOCK; ++s) {
            uint32_t salt = salt_base ^ (round32 * 2654435769u) ^ (s * 0x9E3779B9u);
            golden[s] = block_pattern(round32, s, salt);
        }

        uint64_t w = wptr;
        w = (w + 8) & RING_MASK;                          /* advance + mask wrap; stays 8B-aligned:
                                                          * RING_MASK+1 = 64K = 8 * 8192 */
        w &= ~7ULL;

        uint64_t r0, r1, r2, r3, r4;
        const uint64_t *g = golden.data();
        asm volatile(
            /* five-register parallel text-block load — the x9..x13 shape */
            "ldp x9,  x10, [%[g], #0]\n\t"
            "ldp x11, x12, [%[g], #16]\n\t"
            "ldr  x13,      [%[g], #32]\n\t"
            /* ring-buffer store burst: write pointer freshly composed then
             * immediately consumed (the addr-capture zero-gap window) */
            "add  x20, %[rp], %[w]\n\t"
            "str  x9,  [x20]\n\t"
            "str  x10, [x20, #8]\n\t"
            "str  x11, [x20, #16]\n\t"
            "str  x12, [x20, #24]\n\t"
            "str  x13, [x20, #32]\n\t"
            /* immediate read-back — store-to-load back-to-back window */
            "ldr  %x[r0], [x20]\n\t"
            "ldr  %x[r1], [x20, #8]\n\t"
            "ldr  %x[r2], [x20, #16]\n\t"
            "ldr  %x[r3], [x20, #24]\n\t"
            "ldr  %x[r4], [x20, #32]\n\t"
            : [r0] "=r"(r0), [r1] "=r"(r1), [r2] "=r"(r2), [r3] "=r"(r3), [r4] "=r"(r4)
            : [g] "r"(g), [rp] "r"(rp), [w] "r"(w)
            : "x9", "x10", "x11", "x12", "x13", "x20", "memory");

        wptr = w;

        const uint64_t rb[NBLOCK] = { r0, r1, r2, r3, r4 };
        for (unsigned s = 0; s < NBLOCK; ++s) {
            if (rb[s] != golden[s]) {
                uint64_t got = rb[s];
                unsigned got_slot = (unsigned)((got >> 16) & 0xff);
                uint32_t got_round = (uint32_t)((got >> 24) & 0xffffff);
                if (got == 0)
                    report_fail_msg("%s: text-block miscompare round=%zu slot=%u ZERO capture",
                                     test->id, round, s);
                else if ((got >> 48) != MAGIC_HI)
                    report_fail_msg("%s: text-block miscompare round=%zu slot=%u got=0x%016lx "
                                     "want=0x%016lx — non-tag garbage (in-flight raw corruption)",
                                     test->id, round, s, (unsigned long)got,
                                     (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: text-block miscompare round=%zu slot=%u got-tag decodes "
                                     "round=%u slot=%u (stale/wrong-slot capture; want round=%u slot=%u) "
                                     "got=0x%016lx want=0x%016lx",
                                     test->id, round, s, got_round, got_slot, round32, s,
                                     (unsigned long)got, (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int printk_text_vortex_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(printk_text_vortex, "printk-shaped GPR text-block vortex (0203 panic reverse-engineering): five-register parallel 8B text load (ldp/ldp/ldr — the vprintk_emit+0x2d8 x9..x13 corpse shape) into a masked private ring with immediate read-back; every loaded value compared against an independent golden — in-flight corruption surfaces as miscompare, never as a pointer deref; self-describing round/slot tags give wrong-value vs stale-capture vs zero triage")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = printk_text_vortex_init,
    .test_run = printk_text_vortex_run,
    .test_cleanup = printk_text_vortex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
