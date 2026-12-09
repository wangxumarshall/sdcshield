/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @copyright
 * Copyright 2022 Intel Corporation.
 *
 * @test @b neon_rot_ldr_at_top_replay
 * @parblock
 * Trigger-value replay chassis of neon_rot_ldr_at_top_rowmajor_gps
 * (2026-12-09, user hypothesis experiment).
 *
 * HYPOTHESIS UNDER TEST: the 2026-09-13 P0' campaign captured 87 SDC
 * trigger events on core 179 with the GPS-tagged pattern as the input
 * (verified 2026-12-09: all 87 workspace dumps match the deterministic
 * tag encoding word-for-word — the "collected trigger values" ARE this
 * pattern).  Fixed inputs (fixed seed) historically mostly do NOT
 * trigger (9/10 seeds zero over long windows); the untried middle
 * ground is replaying the trigger-associated values in a FIXED
 * ROTATING ORDER.  Three runtime modes answer it from ONE binary
 * (layout held constant — the 30x dump-suppression lesson forbids
 * cross-file rate comparison):
 *
 *   SDC_REPLAY_MODE=0  static replay     — region 0 (original order),
 *                                          never advances (parent-
 *                                          equivalent value regime)
 *   SDC_REPLAY_MODE=1  value rotation    — the collected sequence
 *                                          marches one slot per sweep
 *                                          through R phase-shifted
 *                                          regions (the hypothesis arm)
 *   SDC_REPLAY_MODE=2  address rotation  — pointers advance over R
 *                                          IDENTICAL regions: same
 *                                          addresses/footprint as mode
 *                                          1, values never change (the
 *                                          confound control)
 *
 * Design ladder: mode1 vs mode2 isolates the VALUE-phase effect;
 * mode2 vs the unmodified _gps parent (run as anchor) isolates the
 * address/footprint/layout delta; mode0 vs parent isolates layout only.
 *
 * The hot loop is the family skeleton, C++-identical to the gps
 * parent (scratch ldr at top + 2-src loads + i%4 rotating ALU +
 * back-to-back str/str + rowmajor alternating sweeps + cold-path
 * memcmp), reading through a per-thread view struct so the field-offset
 * load shape (per-element base reload) is preserved.  NO dump block
 * (dump cold branches suppress the trigger ~30x); fails report
 * mode/region/sweep inline.
 *
 * Tag layout (one 64-bit word), identical to the gps parent:
 *   bits 63..48  magic (srcA=0xA5A5 / srcB=0x5A5A / scratch=0x0F0F)
 *   bits 47..32  byte_off (the ORIGINAL slot's byte offset — a rotated
 *                word keeps its identity tag, so provenance decodes)
 *   bits 31..16  ~byte_off   bits 15..0  generation (=0)
 * @endparblock
 */

#include "sandstone.h"
#include <cstdint>
#include <cstring>
#include <cstdlib>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define REPLAY_COUNT    1024
#define REPLAY_REGIONS 16

#define REPLAY_MAGIC_A   0xA5A5ULL
#define REPLAY_MAGIC_B   0x5A5AULL
#define REPLAY_MAGIC_SCR 0x0F0FULL

struct ReplayData {
    uint64x2_t *srcA_shift;      /* R regions, phase-shifted fill   */
    uint64x2_t *srcB_shift;
    uint64x2_t *expected_shift;
    uint64x2_t *srcA_ident;      /* R regions, identical fill       */
    uint64x2_t *srcB_ident;
    uint64x2_t *expected_ident;
    uint64x2_t *scratch;
    int         mode;            /* 0 static / 1 rotate-shifted / 2 rotate-identical */
};

/* Same field layout as the parent chassis' data struct — the hot loop
 * below reads through it exactly like the parent reads through its
 * shared struct.  Pointer members are volatile so the compiler keeps
 * the per-element BASE RELOAD from memory (part of the frozen family
 * skeleton — objdump-verified against the parent; without volatile GCC
 * hoists the bases into registers and the loop loses 3 loads). */
struct ReplayView {
    uint64x2_t * volatile srcA;
    uint64x2_t * volatile srcB;
    uint64x2_t * volatile scratch;
    uint64x2_t * volatile expected;
};

#if defined(__aarch64__)

static inline void store_vec(void *addr, uint64x2_t val) {
    vst1q_u64(static_cast<uint64_t *>(addr), val);
}

static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

#endif

static inline uint64_t replay_tag(uint64_t magic, uint64_t byte_off, uint64_t gen) {
    return (magic                      << 48)
         | ((byte_off        & 0xFFFFULL) << 32)
         | ((~byte_off       & 0xFFFFULL) << 16)
         |  (gen             & 0xFFFFULL);
}

/* Fill one element slot with the ORIGINAL element j's tagged word
 * (identity tag travels with the value). */
static inline void fill_elem(uint64x2_t *a, uint64x2_t *b, int j) {
    const uint64_t byte = static_cast<uint64_t>(j) * 16;
    store_vec(a, vcombine_u64(vcreate_u64(replay_tag(REPLAY_MAGIC_A, byte + 0, 0)),
                              vcreate_u64(replay_tag(REPLAY_MAGIC_A, byte + 8, 0))));
    store_vec(b, vcombine_u64(vcreate_u64(replay_tag(REPLAY_MAGIC_B, byte + 0, 0)),
                              vcreate_u64(replay_tag(REPLAY_MAGIC_B, byte + 8, 0))));
}

/* golden (issue #373): scalar independent recomputation — pure C integer
 * ops on the scalar pipeline, never the NEON units under test.  Computed
 * PER REGION: the op phase follows the POSITION (i%4), the operands are
 * whatever that region's slot holds. */
static void compute_expected(uint64x2_t *expected, const uint64x2_t *a,
                              const uint64x2_t *b) {
    const uint64_t *sa = reinterpret_cast<const uint64_t *>(a);
    const uint64_t *sb = reinterpret_cast<const uint64_t *>(b);
    uint64_t       *ex = reinterpret_cast<uint64_t *>(expected);
    for (int e = 0; e < 2 * REPLAY_COUNT; e++) {
        switch ((e / 2) % 4) {   /* op phase: vector index % 4 */
            case 0: ex[e] = sa[e] + sb[e]; break;
            case 1: ex[e] = sa[e] ^ sb[e]; break;
            case 2: ex[e] = sa[e] & sb[e]; break;
            case 3: ex[e] = sa[e] | sb[e]; break;
        }
    }
}

static int replay_init(struct test *test) {
    auto *data = static_cast<ReplayData *>(malloc(sizeof(ReplayData)));

    const size_t region_bytes = REPLAY_COUNT * sizeof(uint64x2_t);
    data->srcA_shift    = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->srcB_shift    = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->expected_shift= static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->srcA_ident    = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->srcB_ident    = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->expected_ident= static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_REGIONS * region_bytes));
    data->scratch       = static_cast<uint64x2_t *>(aligned_alloc(64, region_bytes));

    for (int i = 0; i < REPLAY_COUNT; i++) {
        const uint64_t byte = static_cast<uint64_t>(i) * 16;
        store_vec(&data->scratch[i], vcombine_u64(vcreate_u64(replay_tag(REPLAY_MAGIC_SCR, byte + 0, 0)),
                                                  vcreate_u64(replay_tag(REPLAY_MAGIC_SCR, byte + 8, 0))));
    }
    /* Phase-shifted pool: region r element i carries the collected
     * sequence's element (i+r) — the values march one slot per region.
     * Identical pool: every region holds the original sequence. */
    for (int r = 0; r < REPLAY_REGIONS; r++) {
        for (int i = 0; i < REPLAY_COUNT; i++) {
            fill_elem(&data->srcA_shift[r * REPLAY_COUNT + i],
                      &data->srcB_shift[r * REPLAY_COUNT + i],
                      (i + r) % REPLAY_COUNT);
            fill_elem(&data->srcA_ident[r * REPLAY_COUNT + i],
                      &data->srcB_ident[r * REPLAY_COUNT + i],
                      i);
        }
        compute_expected(&data->expected_shift[r * REPLAY_COUNT],
                         &data->srcA_shift[r * REPLAY_COUNT],
                         &data->srcB_shift[r * REPLAY_COUNT]);
        compute_expected(&data->expected_ident[r * REPLAY_COUNT],
                         &data->srcA_ident[r * REPLAY_COUNT],
                         &data->srcB_ident[r * REPLAY_COUNT]);
    }

    const char *m = getenv("SDC_REPLAY_MODE");
    int mode = m ? atoi(m) : 0;
    if (mode < 0 || mode > 2) {
        log_warning("neon_rot_ldr_at_top_replay: SDC_REPLAY_MODE=%d 越界, clamp 为 0", mode);
        mode = 0;
    }
    data->mode = mode;

    test->data = data;
    return EXIT_SUCCESS;
}

static int replay_run(struct test *test, int /*cpu*/) {
    auto *data = static_cast<ReplayData *>(test->data);

    uint64x2_t *temp = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_COUNT * sizeof(uint64x2_t)));
    uint64x2_t *dst  = static_cast<uint64x2_t *>(aligned_alloc(64, REPLAY_COUNT * sizeof(uint64x2_t)));

    const bool ident = (data->mode == 2);
    uint64x2_t *poolA = ident ? data->srcA_ident     : data->srcA_shift;
    uint64x2_t *poolB = ident ? data->srcB_ident     : data->srcB_shift;
    uint64x2_t *poolE = ident ? data->expected_ident : data->expected_shift;

    ReplayView view;
    view.srcA     = poolA;
    view.srcB     = poolB;
    view.scratch  = data->scratch;
    view.expected = poolE;

    uint64_t sweep = 0;
    TEST_LOOP(test, 1 << 13) {
        const bool ascending = (sweep & 1) == 0;
        for (int n = 0; n < REPLAY_COUNT; n++) {
            const int i = ascending ? n : (REPLAY_COUNT - 1 - n);

            uint64x2_t unused_x = load_vec(&view.scratch[i]);
            (void)unused_x;

            uint64x2_t a = load_vec(&view.srcA[i]);
            uint64x2_t b = load_vec(&view.srcB[i]);
            uint64x2_t res;

            switch (i % 4) {
                case 0: res = vaddq_u64(a, b); break;
                case 1: res = veorq_u64(a, b); break;
                case 2: res = vandq_u64(a, b); break;
                case 3: res = vorrq_u64(a, b); break;
            }

            store_vec(&temp[i], res);
            store_vec(&dst[i], res);
        }
        sweep++;

        if (memcmp(dst, view.expected, REPLAY_COUNT * sizeof(uint64x2_t)) != 0) {
            /* COLD path only — no dump block (the 30x dump-suppression
             * lesson); the fail message carries mode/region/sweep. */
            report_fail_msg("neon_rot_ldr_at_top_replay data miscompare "
                            "(mode=%d region=%lu sweep=%lu)",
                            data->mode,
                            static_cast<unsigned long>(
                                (view.srcA - poolA) / REPLAY_COUNT),
                            static_cast<unsigned long>(sweep));
        }

        /* COLD sweep gap: advance the region — the rotation knob.  In
         * mode 0 the view never advances (static replay of the original
         * order); modes 1/2 advance, mode 1 over phase-shifted regions
         * (values march), mode 2 over identical regions (values
         * constant, addresses cycle). */
        if (data->mode) {
            int idx = static_cast<int>((view.srcA - poolA) / REPLAY_COUNT);
            idx = (idx + 1) % REPLAY_REGIONS;
            view.srcA     = poolA + idx * REPLAY_COUNT;
            view.srcB     = poolB + idx * REPLAY_COUNT;
            view.expected = poolE + idx * REPLAY_COUNT;
        }
    }

    free(dst);
    free(temp);
    return EXIT_SUCCESS;
}

static int replay_cleanup(struct test *test) {
    auto *data = static_cast<ReplayData *>(test->data);
    if (data) {
        free(data->srcA_shift);  free(data->srcB_shift);  free(data->expected_shift);
        free(data->srcA_ident);  free(data->srcB_ident);  free(data->expected_ident);
        free(data->scratch);
        free(data);
    }
    return EXIT_SUCCESS;
}

DECLARE_TEST(neon_rot_ldr_at_top_replay, "Trigger-value replay chassis of ldr_at_top_rowmajor_gps: replays the 87-dump-verified GPS-tagged trigger pattern in a fixed rotating order (SDC_REPLAY_MODE 0=static 1=value-rotation 2=address-rotation control) — the 2026-12-09 fixed-order-rotation hypothesis experiment")
    .test_init    = replay_init,
    .test_run     = replay_run,
    .test_cleanup = replay_cleanup,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
