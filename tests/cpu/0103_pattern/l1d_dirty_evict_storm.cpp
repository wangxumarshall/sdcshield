/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b l1d_dirty_evict_storm
 * @parblock
 * L1D dirty-writeback density storm (0103_pattern family,
 * excitation-pressure wave 3, 2026-12-16).
 *
 * The manifestation face of 0103's CPU27: ALL THREE deferred L1 cache
 * errors surfaced at the DIRTY-WRITEBACK boundary (a folded dirty line
 * evicted, RAS catching the bad bit in flight out). l1d_fill_sig_sweep
 * already drives fill->evict->refill over a 768 KiB window, but its
 * RMW density concentrates on the signature windows (16 B per 4 KiB
 * page x 64 reps) — the DIRTY-EVICTION THROUGHPUT is a side effect
 * there, ~1/512 of the lines going dirty per pass. This battery makes
 * that side effect the main axis: EVERY line of the 768 KiB window is
 * load -> fold -> stored EVERY round, so every eviction the 12x-L1D
 * streaming forces is a dirty writeback of the manifestation shape —
 * drain density at the maximum the window geometry allows.
 *
 * Discrimination vs l1d_fill_sig_sweep (disclosed in both headers):
 * sig_sweep owns the SIGNATURE-window axis (concentrated site passes,
 * set-1 hypothesis); this battery owns the DENSITY axis (every line,
 * every round). Same window geometry, same fold operator, orthogonal
 * pressure reads.
 *
 * The fold operator is inherited verbatim from sig_sweep: vaddq(vxor(v,
 * EMASK), AMASK) — the XOR/ADD interleave is non-associative, CSE-proof
 * by construction (the l1d_rw_resident self-inverse death precedent).
 * The golden is a private mirror buffer folded by the identical operator
 * sequence; the round verdict is a full-buffer element-exact compare.
 * The fill uses vst1q direct stores — every line is BORN dirty, so the
 * streaming eviction pressure starts from the first pass (no clean-line
 * grace period).
 *
 * KNOWN BOUNDARY (honest, inherited + new):
 *   - steady-state drain is NOT burst drain: writebacks here ride the
 *     streaming eviction cadence (one per line-touch miss), not the
 *     burst drain of a whole-set dirty eviction — that shape belongs
 *     to l1d_set_thrash_assoc (wave 3's fourth battery);
 *   - a corruption whose net effect equals the correct fold passes
 *     (fixed-point coincidence, ~2^-64 per word);
 *   - inter-pass states are unchecked by design (checking them would
 *     halve the pressure face).
 * INJ1/INJ2 compile-time detector self-test arms (never defined in
 * meson): INJ1 corrupts one load in flight before the fold; INJ2
 * drops one store (the word ends one fold behind).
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

static constexpr size_t BLOCKS = 48;       /* 48 x 16 KiB = 768 KiB (12x L1D) */
static constexpr size_t WORDS_PER_BLOCK = 2048;   /* 16 KiB / 8 B */
static constexpr size_t TOTAL_WORDS = BLOCKS * WORDS_PER_BLOCK;

#if defined(__aarch64__)
namespace {
constexpr uint64x2_t EMASK = {0x5A5A5A5A5A5A5A5AULL, 0x5A5A5A5A5A5A5A5AULL};
constexpr uint64x2_t AMASK = {0x0101010101010101ULL, 0x0101010101010101ULL};

/* XOR/ADD interleave: non-associative, CSE-proof (inherited from
 * l1d_fill_sig_sweep / the l1d_rw_resident precedent). */
static inline uint64x2_t fold1(uint64x2_t v) {
    return vaddq_u64(veorq_u64(v, EMASK), AMASK);
}

static inline uint64_t rand_u64() { return random64(); }

static inline uint64_t *align64(std::vector<uint64_t> &v) {
    uintptr_t p = (uintptr_t)v.data();
    p = (p + 63) & ~(uintptr_t)63;
    return (uint64_t *)p;
}
} // namespace
#endif /* __aarch64__ */

static int l1d_dirty_evict_storm_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int l1d_dirty_evict_storm_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private window + golden mirror (both 64B-aligned) */
    std::vector<uint64_t> wstore(TOTAL_WORDS + 8);
    std::vector<uint64_t> gstore(TOTAL_WORDS + 8);
    uint64_t *w = align64(wstore);
    uint64_t *g = align64(gstore);

    size_t round = 0;
    TEST_LOOP(test, 1 << 4) {    /* heavy rounds: ~1ms single-thread, ~15ms at 126 threads; batch granularity ~16ms / ~0.25s at full core */
        /* 1. fill BOTH buffers with fresh random q-pairs — direct
         *    vst1q stores, every line BORN dirty in w (the storm
         *    starts evicting dirty from the first pass). */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2) {
            const uint64_t lo = rand_u64(), hi = rand_u64();
            const uint64x2_t v = vsetq_lane_u64(hi, vdupq_n_u64(lo), 1);
            vst1q_u64(&w[i], v);
            vst1q_u64(&g[i], v);
        }

        /* 2. the DENSITY axis: every line of the window, every round —
         *    vld1q -> fold -> vst1q RMW across the FULL 768 KiB. The
         *    12x-L1D streaming forces evictions; every evicted line is
         *    dirty (folded): a writeback of the manifestation shape. */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2) {
            uint64x2_t q = vld1q_u64(&w[i]);
#ifdef INJ1   /* one load corrupted in flight before the fold */
            if (i == 0)
                q = veorq_u64(q, vdupq_n_u64(0x0000000100000001ULL));
#endif
            q = fold1(q);
#ifdef INJ2   /* one store dropped — the word ends one fold behind */
            if (i != 0)
#endif
                vst1q_u64(&w[i], q);
        }

        /* 3. golden mirror: identical operator sequence (no arms). */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2)
            vst1q_u64(&g[i], fold1(vld1q_u64(&g[i])));

        /* 4. verdict: full-buffer element-exact compare. Early lines
         *    were dirty-evicted by the storm — these reads are
         *    compulsory refills riding the delivery path. */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2) {
            const uint64x2_t got = vld1q_u64(&w[i]);
            const uint64x2_t want = vld1q_u64(&g[i]);
            uint64_t wb[2], gb[2];
            memcpy(wb, &got, sizeof(wb));
            memcpy(gb, &want, sizeof(gb));
            if (wb[0] != gb[0] || wb[1] != gb[1]) {
                report_fail_msg("%s: word %zu diverged round=%zu "
                                "got=0x%016lx%016lx want=0x%016lx%016lx — "
                                "GARBAGE (dirty-evict storm: every-line "
                                "RMW, verify read is a compulsory refill "
                                "of the delivery path)",
                                test->id, i, round,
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

static int l1d_dirty_evict_storm_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(l1d_dirty_evict_storm, "L1D dirty-writeback density storm (0103_pattern excitation wave 3, 2026-12-16): CPU27's three deferred L1 cache errors ALL surfaced at the dirty-writeback boundary — this battery makes the eviction DRAIN the main axis (l1d_fill_sig_sweep keeps the signature-window axis): every line of the 768 KiB window (12x L1D) is vld1q -> XOR/ADD fold -> vst1q RMW'd EVERY round, born dirty via direct-store fill, so the streaming eviction pressure is 100% dirty writebacks of the manifestation shape — drain density at the window-geometry maximum; fold operator inherited verbatim (non-associative XOR/ADD interleave, CSE-proof by construction), golden = private mirror folded by the identical sequence, full-buffer element-exact verdict, per-round fresh random q-pairs, ZERO round guard, INJ1/INJ2 compile-time self-test arms never defined in meson; honest boundaries: steady-state drain is NOT burst drain (whole-set dirty eviction belongs to l1d_set_thrash_assoc), fold fixed-point coincidence ~2^-64/word, inter-pass states unchecked by design")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_dirty_evict_storm_init,
    .test_run = l1d_dirty_evict_storm_run,
    .test_cleanup = l1d_dirty_evict_storm_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
