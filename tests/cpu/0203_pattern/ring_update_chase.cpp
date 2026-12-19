/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b ring_update_chase
 * @parblock
 * Self-updating-ring chase (0203_test family, variant V8 —
 * 2026-12-04).
 *
 * The chase batteries draw a fresh random slot every round — the
 * dependent chain lives and dies within one round. This variant
 * closes the chain ACROSS iterations: the cargo fetched in round r
 * picks the slot visited in round r+1 (a true pointer-chase ring,
 * the address of the next leg-1 depends on the previous leg-3's
 * data), AND the fetched cargo is written back into the table
 * entry it came through — so a table entry, when the random walk
 * revisits it (expected within ~SLOTS rounds), reads a value stored
 * a WHOLE ROUND earlier: the load-to-store distance the load-return
 * path must survive spans iterations, not instructions.
 *
 * Two coupled mechanisms per round:
 *   ring:    s_next = got & 0x3f        (cargo picks the next slot —
 *                                       the cross-iteration address
 *                                       dependency; a corrupted cargo
 *                                       diverts the walk itself)
 *   update: tbl[s] = (got & 0x3f) * stride   (cargo written back
 *                                       into the table entry — table
 *                                       contents are dynamic, the
 *                                       compiler can precompute
 *                                       nothing, and a revisit reads
 *                                       data stored rounds ago)
 *
 * The golden accounting stays pure-C: a mirror table (golden_tbl)
 * records what every entry should read; the golden cargo is written
 * to the slot the MIRROR names (want_slot) before the real leg-1
 * reads the live table. A corrupted table entry (or a corrupted
 * write-back) therefore lands the leg-3 fetch on the wrong slot —
 * WRONG-SLOT against the all-slots shadow, with the mirror-vs-live
 * divergence in the message (the update-path attribution).
 *
 * Detection machinery otherwise inherited verbatim from the mlp
 * chassis: stage-1 LSU face (ZERO / WRONG-SLOT / GARBAGE triage),
 * stage-2 ROT-ALU face (vaddq/veorq/vandq/vorrq phase=round%4 vs
 * pure scalar C golden, issue #373 discipline), dead load at round
 * top, temp + results back-to-back double store.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data.
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * not a miscompare, exactly as it was for its victims. Ring
 * boundary, disclosed: a corrupted cargo diverts the walk BEFORE
 * stage-1 reports it (the same round's compare fires first), and a
 * corrupted write-back surfaces only when the walk revisits the
 * entry — random-walk statistics put the revisit within ~SLOTS
 * rounds, but the exact round is not deterministic.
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
static constexpr uint64_t SLOT_MASK   = SLOTS - 1;    /* the cargo's slot picker */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */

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

static int ring_update_chase_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int ring_update_chase_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int ring_update_chase_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    /* sparse cargo region: slot i lives at base + i*SLOT_STRIDE + CARGO_OFF */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* the live table (random legal offsets — dynamic from birth) and its
     * pure-C mirror (what every entry must read) */
    std::vector<uint64_t> tbl(SLOTS);
    std::vector<uint64_t> golden_tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i) {
        tbl[i] = (random64() & SLOT_MASK) * SLOT_STRIDE;
        golden_tbl[i] = tbl[i];
    }

    /* shadow copy of every slot's current cargo — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    size_t round = 0;
    size_t s = (size_t)(random64() & SLOT_MASK);   /* the walk's starting slot */
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. the MIRROR names the slot this round's entry must visit
         *    (entries hold slot*STRIDE offsets — the slot is the offset
         *    with the stride divided out) */
        const size_t want_slot = (size_t)((golden_tbl[s] & OFFSET_MASK) / SLOT_STRIDE);

        /* 2. fresh random cargo + second source + scalar golden, written to
         *    the intended slot + shadow sync */
        uint64_t golden[2];
        uint64_t src2[2];
        uint64_t golden_op[2];
        {
            golden[0] = random64(); golden[1] = random64();
            src2[0] = random64();   src2[1] = random64();
            golden_op[0] = rot_op_scalar(golden[0], src2[0], phase);
            golden_op[1] = rot_op_scalar(golden[1], src2[1], phase);
            memcpy(base + (want_slot * SLOT_STRIDE + CARGO_OFF) / 8, golden, 16);
            memcpy(&shadow[want_slot * 2], golden, 16);
        }

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. leg-1 — the live table read: entry s's CURRENT value (whatever
         *    a previous round's cargo wrote back — the cross-iteration load). */
        uint64_t off = load_u64(&tbl[s]) & OFFSET_MASK;
#ifdef INJ1    /* leg-1 corrupted: folded onto the adjacent legal slot */
        off = ((want_slot + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 5. legs 2+3 — address compose + NEON cargo fetch */
        const uint64x2_t got = load_vec(base + (off + CARGO_OFF) / 8);
        uint64_t back[2];
        memcpy(back, &got, sizeof(back));
#ifdef INJ2    /* leg-3 cargo zeroed */
        back[0] = 0; back[1] = 0;
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        back[0] = 0xfeedfacecafebabeULL; back[1] = 0xdeadbeefdeadbeefULL;
#endif

        /* 6. stage 1 — LSU face: byte-exact compare + triage carrying the
         *    mirror-vs-live divergence for update-path attribution. */
        if (back[0] != golden[0] || back[1] != golden[1]) {
            const uint64_t want_off = golden_tbl[s];
            const bool table_diverged = (off != (want_off & OFFSET_MASK));
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: ring-update chase NEON cargo miscompare "
                                "round=%zu entry=%zu want slot=%zu ZERO capture",
                                test->id, round, s, want_slot);
            } else {
                /* wrong-slot hunt: locate the read-back among all slots'
                 * shadows — a folded garbage offset lands on a real slot */
                long hit_slot = -1;
                for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                    if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                        hit_slot = (long)j;
                }
                if (hit_slot >= 0)
                    report_fail_msg("%s: ring-update chase NEON cargo miscompare "
                                    "round=%zu WRONG-SLOT capture (got matches "
                                    "slot=%ld cargo; want slot=%zu; entry=%zu "
                                    "live off=0x%llx mirror off=0x%llx) — %s "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, want_slot, s,
                                    (unsigned long long)off,
                                    (unsigned long long)want_off,
                                    table_diverged ? "LIVE TABLE DIVERGED FROM "
                                                    "MIRROR (corrupted leg-1 or a "
                                                    "corrupted write-back read back)"
                                                   : "table entry clean (corruption "
                                                    "on the compose/fetch legs)",
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: ring-update chase NEON cargo miscompare "
                                    "round=%zu entry=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx "
                                    "— GARBAGE (in-flight raw corruption on the "
                                    "pinned leg-3 NEON load)",
                                    test->id, round, s, want_slot,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
            }
            return EXIT_FAILURE;
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        const uint64x2_t got_flipped = veorq_u64(got, vdupq_n_u64(1));
#else
        const uint64x2_t got_flipped = got;
#endif

        /* 7. stage 2 — rotating-ALU face vs pure scalar golden; results
         *    double-stored back-to-back. */
        {
            const uint64x2_t t = rot_op_vec(got_flipped, load_vec(src2), phase);
            vst1q_u64(&temp[0], t);
            vst1q_u64(&results[0], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[j]) {
                    report_fail_msg("%s: ROT-ALU miscompare round=%zu entry=%zu "
                                    "slot=%zu phase=%d (read-back cargo matched "
                                    "golden — corruption on the integer ALU face "
                                    "vaddq/veorq/vandq/vorrq) got=0x%016lx want=0x%016lx",
                                    test->id, round, s, want_slot, phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[j]);
                    return EXIT_FAILURE;
                }
            }
        }

        /* 8. the RING + the UPDATE — the cross-iteration closure: the fetched
         *    cargo picks the next slot (the walk's address dependency), and
         *    is written back into the entry it came through (a revisit reads
         *    data stored a whole round — or more — earlier). */
        const size_t s_next = (size_t)(back[0] & SLOT_MASK);
#ifdef INJ5    /* the write-back path corrupted: live table gets the
                * diverted value, the mirror keeps the true one — the
                * divergence surfaces when the walk revisits entry s */
        tbl[s] = (uint64_t)((s_next + 1) & SLOT_MASK) * SLOT_STRIDE;
        golden_tbl[s] = (uint64_t)s_next * SLOT_STRIDE;
#else
        const uint64_t wb = (uint64_t)s_next * SLOT_STRIDE;
        tbl[s] = wb;
        golden_tbl[s] = wb;
#endif
        s = s_next;
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

DECLARE_TEST(ring_update_chase, "self-updating-ring chase (0203_test family variant V8): the dependent chain closed ACROSS iterations — the cargo fetched in round r picks the slot of round r+1 (a true pointer-chase ring, the next leg-1's address depends on the previous leg-3's data) and is written back into the table entry it came through, so a revisited entry reads data stored a whole round (or more) earlier: the load-to-store distance the load-return path must survive spans iterations, not instructions; table contents are dynamic from birth (random legal offsets) so the compiler can precompute nothing; pure-C mirror (golden_tbl) names the slot every entry must visit — the golden cargo is written to the mirror's slot before the live leg-1 reads, so a corrupted table entry or write-back lands the fetch on the wrong slot (WRONG-SLOT with the live-vs-mirror divergence in the message = update-path attribution); stage-1 ZERO/WRONG-SLOT/GARBAGE triage against the all-slots shadow + stage-2 ROT-ALU face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; ring boundary disclosed: a corrupted write-back surfaces only when the walk revisits the entry (revisit within ~SLOTS rounds by random-walk statistics, exact round not deterministic); known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ring_update_chase_init,
    .test_run = ring_update_chase_run,
    .test_cleanup = ring_update_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
