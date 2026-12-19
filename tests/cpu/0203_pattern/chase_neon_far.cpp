/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_far_llc / chase_neon_far_dram
 * @parblock
 * Far-table latency extrapolation of the dependent-chain chase
 * (0203_test family, variant V1 — 2026-12-04).
 *
 * The panic-reverse profile's source-point recipe is "long latency x
 * MLP x all-core concurrency" (docs/cases/
 * 0203-sdc-profile-panic-reverse-20261201.md §3). The MLP axis was
 * multiplied by chase_neon_mlp_k{2,4,8} — but its leg-1 table is
 * L1-resident, so each outstanding leg-1 flies for only a handful of
 * cycles. This battery multiplies the OTHER factor of the recipe:
 * the leg-1 table itself is pushed FAR —
 *
 *   chase_neon_far_llc:  a 16 MB shared random table (LLC domain),
 *   chase_neon_far_dram: a 256 MB shared random table (DRAM domain),
 *
 * so every leg-1 (the sequence-2 champion-chain first leg, the
 * indexed table walk `ldr x20, [x10, x25, lsl #3]`) flies for
 * hundreds of cycles instead of ~5. K=8 rings issue their leg-1
 * fetches back-to-back, none consumed — the round's outstanding
 * exposure window is K x far-latency, BOTH recipe factors multiplied
 * at once.
 *
 * Slot draw THROUGH the far load itself: the far table holds random
 * slot-aligned offsets (filled in test_init); the pure-C shadow_far
 * twin records which slot each entry draws, so the golden can be
 * written to the intended slot BEFORE the far leg-1 actually reads
 * it. A corrupted far load therefore lands the fetch on the wrong
 * slot and the read-back mismatches — triage can distinguish the
 * corrupted leg-1 (WRONG-SLOT against the all-slots shadow, the
 * drawn-offset reported) from a corrupted leg-3 (ZERO / GARBAGE).
 * Draws are without replacement (rejection redraw against the
 * shadow, budget 100): a birthday collision between two rings'
 * intended slots would let ring B's golden write clobber ring A's —
 * a false GARBAGE.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data
 * (random64 goldens, random far-table contents).
 *
 * Memory disclosure: the far table is allocated ONCE in test_init and
 * shared read-only by all per-CPU workers of the forked child
 * (16 MB / 256 MB per RUNNING test process — NOT per-core; the
 * near-field cargo region stays per-worker). init self-check samples
 * the filled table (masked offsets must fold back to their recorded
 * slot).
 *
 * Detection machinery inherited verbatim from the chase_neon_mlp
 * chassis: stage-1 LSU face (byte-exact compare, ZERO / WRONG-SLOT
 * all-slots shadow location / GARBAGE triage — every message carries
 * the ring index), stage-2 ROT-ALU face (read-back cargo x fresh
 * second source through vaddq/veorq/vandq/vorrq phase=round%4 vs
 * pure scalar C golden, issue #373 discipline), dead load at round
 * top (family 55-record signature), back-to-back double store
 * (temp+results).
 *
 * Alternating sweep order: NOT APPLICABLE — the walk is a random
 * far-entry sequence (inherited honestly from the chassis).
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform and
 * dereferences a wild address — that fault mode is a crash, not a
 * miscompare, exactly as it was for its victims. A second inherited
 * boundary specific to this variant: the far table is read-only
 * shared, so a corrupted leg-1 that folds onto a slot no ring drew
 * this round reads a STALE (previous-round) cargo — the all-slots
 * shadow still localizes it as WRONG-SLOT.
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

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t SLOT_STRIDE = 256;     /* sparse layout (sd_rq-geometry flavor) */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;  /* 0x3F00: keeps every
                                                                     * legal slot-aligned offset,
                                                                     * folds garbage onto one */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */
static constexpr size_t   MAX_REDRAW   = 100;   /* rejection-redraw budget */
static constexpr size_t   K = 8;                 /* MLP depth — matches chase_neon_mlp_k8 */
static constexpr size_t   FAR_LLC_BYTES  = 16u << 20;    /* 16 MB  (LLC domain) */
static constexpr size_t   FAR_DRAM_BYTES = 256u << 20;   /* 256 MB (DRAM domain) */

/* Shared far-table state: allocated ONCE in test_init, read-only for
 * every per-CPU worker of the forked child (workers are threads of the
 * same process, so the big table is a single copy). */
struct far_state {
    std::vector<uint64_t> far_tbl;    /* random slot-aligned offsets */
    std::vector<uint64_t> shadow_far;/* slot each entry draws (pure-C twin) */
};

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pins: single-LDR forms pinned, registers free */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}
static inline uint64_t load_u64(const void *addr) {
    uint64_t res;
    __asm__ volatile ("ldr %0, [%1]" : "=r"(res) : "r"(addr) : "memory");
    return res;
}

static inline uint64x2_t rot_op_vec(uint64x2_t a, uint64x2_t b, int phase) {
    switch (phase) {
        case 0: return vaddq_u64(a, b);
        case 1: return veorq_u64(a, b);
        case 2: return vandq_u64(a, b);
        default: return vorrq_u64(a, b);
    }
}
static inline uint64_t rot_op_scalar(uint64_t a, uint64_t b, int phase) {
    switch (phase) {
        case 0: return a + b;
        case 1: return a ^ b;
        case 2: return a & b;
        default: return a | b;
    }
}
} // namespace
#endif /* __aarch64__ */

template <size_t FAR_BYTES>
static int chase_neon_far_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SUCCESS;    /* run() reports the honest SKIP */
#else
    auto *st = new far_state;
    const size_t entries = FAR_BYTES / sizeof(uint64_t);
    st->far_tbl.resize(entries);
    st->shadow_far.resize(entries);
    for (size_t i = 0; i < entries; ++i) {
        const uint64_t slot = random64() % SLOTS;
        st->far_tbl[i] = slot * SLOT_STRIDE;
        st->shadow_far[i] = slot;
    }
    /* init self-check (family gate): a sampled entry's masked offset must
     * fold back onto its recorded slot — otherwise every later round
     * would miscompare structurally. */
    const size_t stride = entries / 1024 + 1;
    for (size_t i = 0; i < entries; i += stride) {
        const uint64_t off = st->far_tbl[i] & OFFSET_MASK;
        if (off / SLOT_STRIDE != st->shadow_far[i]) {
            report_fail_msg("%s: init self-check failed at far entry %zu "
                            "(masked offset %llu folds to slot %llu, recorded %llu)",
                            test->id, i, (unsigned long long)off,
                            (unsigned long long)(off / SLOT_STRIDE),
                            (unsigned long long)st->shadow_far[i]);
            delete st;
            return EXIT_FAILURE;
        }
    }
    test->data = st;
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_far_cleanup(struct test *test)
{
    delete static_cast<far_state *>(test->data);
    test->data = nullptr;
    return EXIT_SUCCESS;
}

template <size_t FAR_BYTES>
static int chase_neon_far_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

    const far_state *st = static_cast<const far_state *>(test->data);
    const size_t entries = st->far_tbl.size();
    const uint64_t *far_tbl = st->far_tbl.data();
    const uint64_t *shadow_far = st->shadow_far.data();

    /* per-worker NEAR-FIELD cargo region — same sparse layout as the
     * chase_neon_mlp chassis (slot i at base + i*SLOT_STRIDE + CARGO_OFF) */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* shadow copy of every slot's current cargo — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. draw K far-table positions whose INTENDED slots are distinct
         *    (rejection redraw against the pure-C shadow — a birthday
         *    collision would let one ring's golden write clobber another
         *    ring's). The intended slot is known via shadow_far WITHOUT
         *    touching the far table: the far read comes below, as leg-1. */
        size_t pos[K];
        size_t want_slot[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                pos[k] = (size_t)(random64() % entries);
                const size_t s = (size_t)shadow_far[pos[k]];
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_slot[j] == s);
                if (!dup) {
                    want_slot[k] = s;
                    break;
                }
                if (++redraws > MAX_REDRAW) {
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu "
                                    "(impossible barring an RNG fault)",
                                    test->id, k);
                    return EXIT_FAILURE;
                }
            }
        }
        /* 2. fresh random cargo, fresh second source and the scalar golden
         *    per ring; goldens written to the INTENDED slots + shadow sync */
        uint64_t golden[K][2];
        uint64_t src2[K][2];
        uint64_t golden_op[K][2];
        for (size_t k = 0; k < K; ++k) {
            golden[k][0] = random64();
            golden[k][1] = random64();
            src2[k][0] = random64();
            src2[k][1] = random64();
            golden_op[k][0] = rot_op_scalar(golden[k][0], src2[k][0], phase);
            golden_op[k][1] = rot_op_scalar(golden[k][1], src2[k][1], phase);
            memcpy(base + (want_slot[k] * SLOT_STRIDE + CARGO_OFF) / 8, golden[k], 16);
            memcpy(&shadow[want_slot[k] * 2], golden[k], 16);
        }

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. PHASE A — the far leg-1: K back-to-back indexed far-table
         *    loads, all issued, NONE consumed yet. This is the variant's
         *    body: the champion chain's first leg pushed into the LLC /
         *    DRAM domain, so each of the K outstanding loads flies for
         *    the far latency, not the L1 latency. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&far_tbl[pos[k]]) & OFFSET_MASK;   /* legs 1 + mask */

#ifdef INJ1    /* far leg-1 corrupted: folded onto the adjacent legal slot */
        off[0] = ((want_slot[0] + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 5. PHASE B — K leg-2 address computes + K back-to-back leg-3
         *    NEON cargo fetches; each fetch waits only on its OWN ring's
         *    far leg-1. A corrupted far leg-1 lands here on the wrong slot. */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);   /* legs 2 + 3 */

#ifdef INJ2    /* leg-3 cargo zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[0], g, sizeof(g)); }
#endif

        /* 6. stage 1 — per-ring LSU face: byte-exact compare + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: ring=%zu far-leg-1 chase NEON cargo "
                                    "miscompare round=%zu want slot=%zu ZERO capture",
                                    test->id, k, round, want_slot[k]);
                } else {
                    /* wrong-slot hunt: locate the read-back among all slots'
                     * shadows — a folded far-leg-1 offset lands on a real
                     * slot (this round's or a stale one) */
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: ring=%zu far-leg-1 chase NEON cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu; "
                                        "drawn far offset=0x%llx) — folded far leg-1 "
                                        "(masked garbage) got=0x%016lx%016lx "
                                        "want=0x%016lx%016lx",
                                        test->id, k, round, hit_slot, want_slot[k],
                                        (unsigned long long)off[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: ring=%zu far-leg-1 chase NEON cargo "
                                        "miscompare round=%zu want slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON load) drawn offset=0x%llx",
                                        test->id, k, round, want_slot[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0],
                                        (unsigned long long)off[k]);
                }
                return EXIT_FAILURE;
            }
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        got[0] = veorq_u64(got[0], vdupq_n_u64(1));
#endif

        /* 7. stage 2 — per-ring rotating-ALU face: the ACTUAL read-back cargo
         *    through the phase-selected integer op vs the scalar golden;
         *    stage 1 just matched the cargo, so a mismatch here sits on the
         *    integer ALU face. Results double-stored back-to-back. */
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: ring=%zu ROT-ALU miscompare round=%zu "
                                    "slot=%zu phase=%d (read-back cargo matched "
                                    "golden — corruption on the integer ALU face "
                                    "vaddq/veorq/vandq/vorrq) got=0x%016lx want=0x%016lx",
                                    test->id, k, round, want_slot[k], phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[k][j]);
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_far_llc_init(struct test *test)
{ return chase_neon_far_init<FAR_LLC_BYTES>(test); }
static int chase_neon_far_llc_run(struct test *test, int cpu)
{ return chase_neon_far_run<FAR_LLC_BYTES>(test, cpu); }

static int chase_neon_far_dram_init(struct test *test)
{ return chase_neon_far_init<FAR_DRAM_BYTES>(test); }
static int chase_neon_far_dram_run(struct test *test, int cpu)
{ return chase_neon_far_run<FAR_DRAM_BYTES>(test, cpu); }

DECLARE_TEST(chase_neon_far_llc, "far-table latency extrapolation of the dependent-chain chase, LLC domain (0203_test family variant V1): the profile source-point recipe is long-latency x MLP x all-core — chase_neon_mlp multiplied the MLP leg with an L1-resident table; this battery pushes the leg-1 table itself FAR (16 MB shared random table, LLC domain), K=8 rings issuing back-to-back far leg-1 fetches none consumed, every outstanding load flying for the far latency — BOTH recipe factors multiplied at once; slot draw goes THROUGH the far load (pure-C shadow_far twin pre-knows the intended slot, rejection redraw), so a corrupted far leg-1 lands the leg-3 fetch on a wrong slot (WRONG-SLOT triage against the all-slots shadow, stale-slot reads still localize); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; memory disclosed: one 16 MB shared table per running test process, near-field cargo per-worker; known boundaries inherited: post-mask composed-address corruption is a wild-address crash as it was for its victims, and a far leg-1 folding onto an undrawn slot reads a stale (previous-round) cargo — still localized as WRONG-SLOT")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_far_llc_init,
    .test_run = chase_neon_far_llc_run,
    .test_cleanup = chase_neon_far_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_far_dram, "far-table latency extrapolation of the dependent-chain chase, DRAM domain (0203_test family variant V1): the profile source-point recipe is long-latency x MLP x all-core — chase_neon_mlp multiplied the MLP leg with an L1-resident table; this battery pushes the leg-1 table itself FAR (256 MB shared random table, DRAM domain), K=8 rings issuing back-to-back far leg-1 fetches none consumed, every outstanding load flying for the far latency — BOTH recipe factors multiplied at once; slot draw goes THROUGH the far load (pure-C shadow_far twin pre-knows the intended slot, rejection redraw), so a corrupted far leg-1 lands the leg-3 fetch on a wrong slot (WRONG-SLOT triage against the all-slots shadow, stale-slot reads still localize); house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; memory disclosed: one 256 MB shared table per running test process, near-field cargo per-worker; known boundaries inherited: post-mask composed-address corruption is a wild-address crash as it was for its victims, and a far leg-1 folding onto an undrawn slot reads a stale (previous-round) cargo — still localized as WRONG-SLOT")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_far_dram_init,
    .test_run = chase_neon_far_dram_run,
    .test_cleanup = chase_neon_far_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
