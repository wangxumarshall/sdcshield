/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b l1d_fill_sig_sweep
 * @parblock
 * L1D fill-path storm + signature-window sweep (0103_pattern family,
 * 2026-12-15, excitation-pressure wave 2).
 *
 * Intelligence input (0103 board, 2026-12-15 cross-board relay): the
 * three CPU27 deferred L1 cache errors share a page-offset signature —
 * PA low bits 0x070 / 0x070 / 0x078, i.e. PA[11:6]=1 (set index) with
 * the corrupt byte in the 16-byte window 0x30-0x3F OF THE LINE
 * (= page offsets 0x70-0x7F), three different processes and pages 57
 * days apart (independent uniform probability ~1/65536). Candidate
 * signature, NOT proven (virtual fault addresses were 0, vendor
 * section zero — PA reporting precision unverified). The 12-08
 * targeted campaign's 36-minute zero-reproduction only bounds the
 * site as intermittent, not absent.
 *
 * This battery is the excitation-pressure response:
 *   1. FILL PRESSURE — the SDC gap per the relay is the L1D
 *      fill/load-delivery path (all three observed events were caught
 *      at the dirty-writeback boundary by the RAS network; the
 *      network never sees a bad fill survive to a consumer). A 768 KiB
 *      working set (12x a 64 KiB L1D) streams fill -> evict -> refill
 *      continuously: every verify-pass read of all but the last
 *      L1D-worth of lines is a compulsory refill, and every eviction
 *      of a folded (dirty) line is a writeback — the exact traffic
 *      shape the fault site sits on.
 *   2. SIGNATURE SWEEP — any contiguous 16 KiB from a 64-byte-aligned
 *      base covers every (PA[11:6], line-offset) combination exactly
 *      once (PA[11:0]==VA[11:0] for 4 KiB pages), so the full sweep is
 *      signature-independent coverage; ON TOP of that, every 4 KiB
 *      page's suspected window (page offset 0x70-0x7F = set 1, line
 *      bytes 0x30-0x3F) gets SIG_REPS extra read-modify-write passes
 *      through the window as ONE 16-byte vld1q_u64 -> fold ->
 *      vst1q_u64 — concentrated load-hit AND dirty-store traffic at
 *      the candidate site, per page, per round.
 *
 * The fold operator interleaves XOR and ADD (non-associative) so no
 * compiler can fold the repetition away — the same CSE death the
 * first l1d_rw_resident draft died of (objdump-proven, fixed there).
 * The golden is a private mirror buffer folded by the identical
 * operator sequence; the round verdict is a full-buffer element-exact
 * compare (every word, with a SIG-WINDOW / DATA annotation on the
 * failing word so a hit localizes against the candidate signature
 * immediately).
 *
 * Per round: the whole window refilled with fresh full-width random
 * u64 bit patterns (random NEON data in the rawest sense). Detection:
 * full-buffer compare, ZERO round guard. INJ1/INJ2 are compile-time
 * detector self-test arms (never defined in meson): INJ1 corrupts one
 * site load in flight, INJ2 drops one site store (word ends one fold
 * behind).
 * Honest boundaries: (a) a corruption whose net effect equals the
 * correct fold passes (fixed-point coincidence, ~2^-64 per word);
 * (b) inter-pass states are unchecked by design (checking them would
 * halve the pressure face); (c) the signature window emphasis
 * maximizes exposure IF the candidate signature is real — the sweep
 * half keeps the battery useful if it is not.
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
static constexpr size_t WORDS_PER_PAGE = 512;     /* 4 KiB / 8 B */
static constexpr size_t SIG_WORD = 14;     /* page offset 0x70 / 8 — the */
                                           /* triple-event window as a   */
                                           /* 16B q-word pair {14,15}    */
static constexpr size_t SIG_REPS = 64;     /* concentrated site passes */

#if defined(__aarch64__)
namespace {
constexpr uint64x2_t EMASK = {0x5A5A5A5A5A5A5A5AULL, 0x5A5A5A5A5A5A5A5AULL};
constexpr uint64x2_t AMASK = {0x0101010101010101ULL, 0x0101010101010101ULL};

/* XOR/ADD interleave: non-associative, CSE-proof (l1d_rw_resident
 * precedent — the self-inverse veor-only design was deleted whole). */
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

static int l1d_fill_sig_sweep_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int l1d_fill_sig_sweep_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* per-worker private window + golden mirror (both 64B-aligned so
     * page offset 0x70 is a true cache-line-window address) */
    std::vector<uint64_t> wstore(TOTAL_WORDS + 8);
    std::vector<uint64_t> gstore(TOTAL_WORDS + 8);
    uint64_t *w = align64(wstore);
    uint64_t *g = align64(gstore);

    size_t round = 0;
    TEST_LOOP(test, 1 << 4)    /* heavy rounds (~1ms single-thread, ~15ms at 126 threads): batch granularity ~16ms / ~0.25s at full core */ {
        /* 1. fill: fresh random data into window AND golden mirror */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2) {
            const uint64_t lo = rand_u64(), hi = rand_u64();
            const uint64x2_t v = vsetq_lane_u64(hi, vdupq_n_u64(lo), 1);
            vst1q_u64(&w[i], v);
            vst1q_u64(&g[i], v);
        }

        /* 2. signature-window RMW storm on the window: SIG_REPS passes,
         *    each walking every 4 KiB page's suspected 16B window. The
         *    ~3 KiB page-window set stays L1D-resident across reps —
         *    concentrated load-hit + dirty-store traffic at the site. */
        const size_t pages = TOTAL_WORDS / WORDS_PER_PAGE;
        for (size_t rep = 0; rep < SIG_REPS; ++rep) {
            for (size_t pg = 0; pg < pages; ++pg) {
                uint64_t *const site = &w[pg * WORDS_PER_PAGE + SIG_WORD];
                uint64x2_t q = vld1q_u64(site);
#ifdef INJ1   /* one site load corrupted in flight */
                if (pg == 0 && rep == SIG_REPS / 2)
                    q = veorq_u64(q, vdupq_n_u64(0x0000000100000001ULL));
#endif
                q = fold1(q);
#ifdef INJ2   /* one site store lost — word ends one fold behind */
                if (!(pg == 0 && rep == SIG_REPS / 2))
#endif
                    vst1q_u64(site, q);
            }
        }

        /* 3. golden mirror: identical operator sequence on the mirror's
         *    windows (no injection arms — the golden stays clean). */
        for (size_t rep = 0; rep < SIG_REPS; ++rep) {
            for (size_t pg = 0; pg < pages; ++pg) {
                uint64_t *const site = &g[pg * WORDS_PER_PAGE + SIG_WORD];
                vst1q_u64(site, fold1(vld1q_u64(site)));
            }
        }

        /* 4. verdict: full-buffer compare. Early words were evicted by
         *    the 768 KiB fill+fold traffic — these reads are compulsory
         *    refills: the fill/load-delivery path is the exercised face. */
        for (size_t i = 0; i < TOTAL_WORDS; i += 2) {
            const uint64x2_t got = vld1q_u64(&w[i]);
            const uint64x2_t want = vld1q_u64(&g[i]);
            uint64_t wb[2], gb[2];
            memcpy(wb, &got, sizeof(wb));
            memcpy(gb, &want, sizeof(gb));
            if (wb[0] != gb[0] || wb[1] != gb[1]) {
                const size_t word_in_page = i % WORDS_PER_PAGE;
                const bool is_sig = (word_in_page == SIG_WORD ||
                                     word_in_page == SIG_WORD + 1);
                report_fail_msg("%s: word %zu (%s) diverged round=%zu "
                                "got=0x%016lx%016lx want=0x%016lx%016lx — "
                                "%s (fill-refill read of the delivery path; "
                                "SIG-WINDOW = inside the triple-event "
                                "candidate 16B window)",
                                test->id, i, is_sig ? "SIG-WINDOW" : "DATA",
                                round,
                                (unsigned long)wb[1], (unsigned long)wb[0],
                                (unsigned long)gb[1], (unsigned long)gb[0],
                                is_sig ? "signature-window corruption"
                                       : "corruption outside the window");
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

static int l1d_fill_sig_sweep_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(l1d_fill_sig_sweep, "L1D fill-path storm + signature-window sweep (0103_pattern excitation wave 2, 2026-12-15): 0103 CPU27's three deferred L1 cache errors share a page-offset signature — PA low bits 0x070/0x070/0x078 = set index PA[11:6]=1 with the corrupt byte in the line's 0x30-0x3F 16B window (= page offsets 0x70-0x7F), three processes and pages 57 days apart (independent ~1/65536, candidate NOT proven, virtual fault addresses were 0); this battery answers with (1) FILL PRESSURE — a 768 KiB working set (12x L1D) streams fill->evict->refill so every verify read is a compulsory refill through the delivery path the RAS network never covers (all three observed events were caught at dirty-writeback), and every folded-line eviction is a writeback of the manifestation shape; (2) SIGNATURE SWEEP — any contiguous 16 KiB from a 64B-aligned base covers every (PA[11:6], line offset) combination once (PA[11:0]==VA[11:0] for 4K pages), full coverage is signature-independent, PLUS every page's suspected 16B window gets 64 concentrated vld1q_u64 -> XOR/ADD fold -> vst1q_u64 RMW passes (non-associative interleave, CSE-proof by construction — the l1d_rw_resident precedent); golden = private mirror folded by the identical operator sequence, full-buffer element-exact compare with SIG-WINDOW/DATA annotation for instant localization against the candidate signature; per round the whole window refilled with fresh full-width random u64 bit patterns; ZERO round guard, INJ1/INJ2 compile-time detector self-test arms never defined in meson; honest boundaries: fold fixed-point coincidence (~2^-64/word) passes, inter-pass states unchecked by design, and the window emphasis maximizes exposure only IF the candidate signature is real — the sweep half keeps the battery useful if it is not")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_fill_sig_sweep_init,
    .test_run = l1d_fill_sig_sweep_run,
    .test_cleanup = l1d_fill_sig_sweep_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
