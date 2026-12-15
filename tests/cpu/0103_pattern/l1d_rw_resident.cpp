/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b l1d_rw_resident
 * @parblock
 * L1D-resident read-modify-write对流 (0103_pattern family, 2026-12-15).
 *
 * 0103 CPU27's fault site is IN the L1D (three deferred L1 cache errors
 * on the same core, one killing xhpcg at the writeback boundary). The
 * RAS network catches the dirty-line eviction; what it never sees is a
 * bad value surviving the load-hit path. This battery keeps a window
 * small enough to stay L1D-resident and hammers the read-modify-write
 * face on it: per round the window is refilled with fresh full-width
 * random data (u64 bit patterns — "random NEON data" in the rawest
 * sense), the golden is precomputed by folding the write-time snapshot
 * through the same pass operator, and then PASSES full-window
 * vld1q_u64 -> veorq -> vaddq -> vst1q_u64 passes hammer the window.
 * The pass operator interleaves XOR and ADD deliberately: XOR/ADD
 * interleaving is not associative, so no compiler can fold PASSES
 * passes into one constant — the first draft's self-inverse veor-only
 * design was CSE'd away whole (objdump: the storm loop became a bare
 * counter loop; that is a zero-pressure fake test, fixed here). A bad
 * load writes the bad value through the fold; a lost store leaves the
 * word one fold behind; the round verdict compares the full window
 * against the folded golden. All traffic is L1D-resident by
 * construction (32 KiB window, 16-byte q-words, plain in-order sweep) —
 * the maximum-bandwidth pressure shape for the level the fault lives
 * at, unlike the L2/L3 sliding-window batteries that escape L1.
 *
 * Pure intrinsics datapath (zero asm — the pressure face is the
 * ldr/str pair the intrinsics lower to, and the whole window is the
 * pinned window). Detection: full-window u64 compare per round, ZERO
 * round guard, folded write-time golden. INJ1/INJ2 are compile-time
 * detector self-test arms (never defined in meson).
 * Honest boundary: the fold chain is deterministic, so a corruption
 * whose net effect equals the correct fold would pass (probability
 * 2^-64 per q-word); inter-pass states are unchecked by design
 * (checking them would halve the pressure face).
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

static constexpr size_t QWORDS = 2048;        /* 2048 * 16 B = 32 KiB window */
static constexpr size_t PASSES = 64;         /* RMW passes per round */

#if defined(__aarch64__)
namespace {
constexpr uint64x2_t EMASK = {0x5A5A5A5A5A5A5A5AULL, 0x5A5A5A5A5A5A5A5AULL};
constexpr uint64x2_t AMASK = {0x0101010101010101ULL, 0x0101010101010101ULL};

/* exact-domain random u64: full-width random bits */
static inline uint64_t rand_u64() { return random64(); }
} // namespace
#endif /* __aarch64__ */

static int l1d_rw_resident_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int l1d_rw_resident_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private window + snapshot — zero shared writable state */
    std::vector<uint64_t> win(QWORDS * 2);
    std::vector<uint64_t> snap(QWORDS * 2);
    uint64_t *w = win.data();
    uint64_t *g = snap.data();

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        /* 1. refill with fresh random data; snapshot the write-time
         *    original and precompute the folded golden terminal state.
         *    NOTE the operator design: each pass applies veor(E) then
         *    vadd(A) — XOR/ADD interleaved is NOT associative, so the
         *    compiler cannot fold PASSES passes into one constant XOR
         *    (the self-inverse veor-only design was CSE'd away whole:
         *    the storm vanished, objdump-proven). */
        for (size_t i = 0; i < QWORDS * 2; i += 2) {
            const uint64_t lo = rand_u64(), hi = rand_u64();
            const uint64x2_t v = vsetq_lane_u64(hi, vdupq_n_u64(lo), 1);
            vst1q_u64(&w[i], v);
            vst1q_u64(&g[i], v);   /* g becomes the FOLDED golden below */
        }
        for (size_t i = 0; i < QWORDS * 2; i += 2) {
            uint64x2_t v = vld1q_u64(&g[i]);
            for (size_t p = 0; p < PASSES; ++p) {
                v = vaddq_u64(veorq_u64(v, EMASK), AMASK);
            }
            vst1q_u64(&g[i], v);
        }

        /* 2. the L1D-resident RMW storm: PASSES full-window passes of
         *    vld1q -> veor -> vadd -> vst1q. */
        for (size_t p = 0; p < PASSES; ++p) {
            for (size_t i = 0; i < QWORDS * 2; i += 2) {
#ifdef INJ1   /* one load corrupted in flight mid-storm */
                uint64x2_t v = vld1q_u64(&w[i]);
                if (p == PASSES / 2 && i == 1024)
                    v = veorq_u64(v, vdupq_n_u64(0x0000000100000001ULL));
                vst1q_u64(&w[i], vaddq_u64(veorq_u64(v, EMASK), AMASK));
#else
                const uint64x2_t v = vld1q_u64(&w[i]);
                vst1q_u64(&w[i], vaddq_u64(veorq_u64(v, EMASK), AMASK));
#endif
            }
        }
#ifdef INJ2   /* lost store: apply one fewer fold to word 1024 by
                 * undoing a single veor+vadd on the terminal state */
        { uint64x2_t v = vld1q_u64(&w[1024]);
          v = vsubq_u64(v, AMASK);
          v = veorq_u64(v, EMASK);
          vst1q_u64(&w[1024], v); }
#endif

        /* 3. verdict: full-window compare vs the folded golden */
        for (size_t i = 0; i < QWORDS * 2; i += 2) {
            const uint64x2_t got = vld1q_u64(&w[i]);
            const uint64x2_t want = vld1q_u64(&g[i]);
            uint64_t gb[2], wb[2];
            memcpy(gb, &want, sizeof(gb));
            memcpy(wb, &got, sizeof(wb));
            if (gb[0] != wb[0] || gb[1] != wb[1]) {
                report_fail_msg("%s: window qword %zu (lane pair) diverged "
                                "round=%zu got=0x%016lx%016lx "
                                "want=0x%016lx%016lx — L1D-resident RMW "
                                "corruption (lost store sticks at the XOR "
                                "intermediate, bad load writes through)",
                                test->id, i / 2, round,
                                (unsigned long)wb[1], (unsigned long)wb[0],
                                (unsigned long)gb[1], (unsigned long)gb[0]);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }

    if (round == 0) {
        report_fail_msg("%s: TEST_LOOP never executed a round — "
                        "silent no-op, refusing to pass", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int l1d_rw_resident_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(l1d_rw_resident, "L1D-resident read-modify-write对流 (0103_pattern, 2026-12-15): 0103 CPU27's fault site is IN the L1D (three same-core deferred L1 cache errors, one killing xhpcg at the writeback boundary — RAS catches the dirty-line eviction but never sees a bad value surviving the load-hit path); this battery keeps a 32 KiB window L1D-resident by construction and hammers the RMW face on it — per round fresh full-width random u64 bit patterns refilled, the golden precomputed by folding the write-time snapshot through the same pass operator, then 64 full-window vld1q_u64 -> veorq -> vaddq -> vst1q_u64 passes with the XOR/ADD interleave deliberately chosen because it is NOT associative and no compiler can fold the passes away (the first draft's self-inverse veor-only design was CSE'd away whole — objdump-proven zero-pressure fake, fixed); a bad load writes through the fold, a lost store leaves the word one fold behind, full-window compare per round; all traffic stays at the level the fault lives at, unlike the L2/L3 sliding batteries that escape L1; pure intrinsics datapath, zero asm; ZERO round guard, folded write-time golden, INJ1/INJ2 compile-time detector self-test arms never defined in meson; honest boundary: a corruption whose net effect equals the correct fold passes (2^-64 per q-word), inter-pass states unchecked by design (checking them would halve the pressure face)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_rw_resident_init,
    .test_run = l1d_rw_resident_run,
    .test_cleanup = l1d_rw_resident_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
