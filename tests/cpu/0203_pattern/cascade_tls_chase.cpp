/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b cascade_tls_chase
 * @parblock
 * Sequence-1 x sequence-2 cascade (0203_test family, variant V6 —
 * 2026-12-04).
 *
 * The two highest-frequency victim sequences of this machine's
 * lesion (physical core 31, load-return path), chained head to
 * tail: sequence 1 (the TLS name-tag chain — mrs tpidr_el0; load
 * from [tpidr+off]; the loaded value consumed as an INDEX — six
 * independent SIGSEGV autopsies all on this one shape) feeds its
 * read-back DIRECTLY into sequence 2 (the champion-chain — indexed
 * table load, address compose, NEON cargo fetch). One round:
 *
 *   leg-0 (seq 1): load the thread's TLS random block — the
 *          value plays the role thread_num played for its victims;
 *   leg-1..3 (seq 2): the TLS read-back picks the table entry
 *          (slot), the entry's offset composes the address, the
 *          NEON fetch collects the cargo.
 *
 * A corrupted TLS read-back therefore propagates THREE hops before
 * it surfaces (wrong slot value -> wrong offset -> wrong cargo) —
 * the dependent-chain deepened by the sequence-1 prefix. The triage
 * carries the WHOLE chain in the message: want_tls / got_tls / the
 * folded slot — when got_tls differs from want_tls the corruption
 * sits on the sequence-1 face (TLS leg); when got_tls is clean the
 * blame shifts to the table/compose legs (sequence-2 face).
 *
 * The TLS block is a real __thread object referenced directly
 * inside the loop (the compiler materializes the natural
 * tpidr-based address — the family's compiler-addressed TLS
 * discipline from tls_neon_vortex_intr), rewritten with fresh
 * random data every round; the LOAD is the house single-LDR pin.
 *
 * Detection machinery otherwise inherited verbatim from the mlp
 * chassis: stage-1 LSU face (byte-exact compare, ZERO / WRONG-SLOT
 * all-slots shadow location / GARBAGE triage), stage-2 ROT-ALU
 * face (vaddq/veorq/vandq/vorrq phase=round%4 vs pure scalar
 * golden, issue #373 discipline), dead load at round top, temp +
 * results back-to-back double store.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data.
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * not a miscompare, exactly as it was for its victims. Cascade
 * boundary: the TLS read-back is consumed by the chain (not
 * pre-compared) — a corrupted value surfaces at the cargo compare,
 * attributed by the chain values in the message, not by an
 * independent stage-0 compare.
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
static constexpr uint64_t SLOT_MASK   = SLOTS - 1;    /* the TLS value's slot picker */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */

/* the sequence-1 object: a real __thread block, referenced directly in
 * the loop so the compiler materializes the natural tpidr address */
static __thread uint64_t tls_casc[2] __attribute__((aligned(16)));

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

static int cascade_tls_chase_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int cascade_tls_chase_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int cascade_tls_chase_run(struct test *test, int cpu)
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

    /* leg-1 table: entry i = slot i's layout offset */
    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * SLOT_STRIDE);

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
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. refresh the TLS block with fresh random data (the C++ writes
         *    take the compiler's natural tpidr-based addresses) — the write
         *    time value IS the golden the leg-0 load must return. */
        const uint64_t want_tls0 = random64();
        const uint64_t want_tls1 = random64();
        tls_casc[0] = want_tls0;
        tls_casc[1] = want_tls1;
        const size_t want_slot = (size_t)(want_tls0 & SLOT_MASK);   /* the intended slot,
                                                                     * pre-known via the write */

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

        /* 4. leg-0 (sequence 1) — the TLS name-tag read: the house-pinned
         *    128-bit load of the thread's block; its read-back feeds the
         *    chain, it is NOT pre-compared (the cascade shape). */
        const uint64x2_t tls_got_v = load_vec(tls_casc);
        uint64_t got_tls[2];
        memcpy(got_tls, &tls_got_v, sizeof(got_tls));
#ifdef INJ1    /* the TLS leg corrupted: one bit flipped on the slot picker */
        got_tls[0] ^= 1;
#endif
        const size_t got_slot = (size_t)(got_tls[0] & SLOT_MASK);

        /* 5. legs 1..2 (sequence 2) — the TLS read-back picks the table
         *    entry; the entry's offset is the champion-chain leg-1. */
        uint64_t off_use = load_u64(&tbl[got_slot]) & OFFSET_MASK;
#ifdef INJ5    /* the table leg corrupted: folded onto the adjacent slot */
        off_use = ((want_slot + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 6. leg-3 (sequence 2) — the NEON cargo fetch at the composed
         *    address. */
        const uint64x2_t got = load_vec(base + (off_use + CARGO_OFF) / 8);
        uint64_t back[2];
        memcpy(back, &got, sizeof(back));
#ifdef INJ2    /* leg-3 cargo zeroed */
        back[0] = 0; back[1] = 0;
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        back[0] = 0xfeedfacecafebabeULL; back[1] = 0xdeadbeefdeadbeefULL;
#endif

        /* 7. stage 1 — LSU face: byte-exact compare + triage carrying the
         *    WHOLE cascade chain (TLS want/got, folded slot) for layered
         *    attribution. */
        if (back[0] != golden[0] || back[1] != golden[1]) {
            const bool tls_bad = (got_tls[0] != want_tls0) || (got_tls[1] != want_tls1);
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: cascade TLS->chase NEON cargo miscompare "
                                "round=%zu want slot=%zu ZERO capture "
                                "(tls want=0x%016lx%016lx got=0x%016lx%016lx)",
                                test->id, round, want_slot,
                                (unsigned long)want_tls1, (unsigned long)want_tls0,
                                (unsigned long)got_tls[1], (unsigned long)got_tls[0]);
            } else {
                /* wrong-slot hunt: locate the read-back among all slots'
                 * shadows — a folded garbage offset lands on a real slot */
                long hit_slot = -1;
                for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                    if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                        hit_slot = (long)j;
                }
                if (hit_slot >= 0)
                    report_fail_msg("%s: cascade TLS->chase NEON cargo miscompare "
                                    "round=%zu WRONG-SLOT capture (got matches "
                                    "slot=%ld cargo; want slot=%zu; tls want=0x%016lx "
                                    "got=0x%016lx) — %s got=0x%016lx%016lx "
                                    "want=0x%016lx%016lx",
                                    test->id, round, hit_slot, want_slot,
                                    (unsigned long)want_tls0, (unsigned long)got_tls[0],
                                    tls_bad ? "corruption on the SEQUENCE-1 TLS leg "
                                             "(three-hop propagation)" :
                                             "corruption on the SEQUENCE-2 table/compose "
                                             "leg (TLS read-back clean)",
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: cascade TLS->chase NEON cargo miscompare "
                                    "round=%zu slot=%zu got=0x%016lx%016lx "
                                    "want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the pinned leg-3 NEON load; tls "
                                    "want=0x%016lx got=0x%016lx)",
                                    test->id, round, want_slot,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0],
                                    (unsigned long)want_tls0, (unsigned long)got_tls[0]);
            }
            return EXIT_FAILURE;
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        const uint64x2_t got_flipped = veorq_u64(got, vdupq_n_u64(1));
#else
        const uint64x2_t got_flipped = got;
#endif

        /* 8. stage 2 — rotating-ALU face: the ACTUAL read-back cargo
         *    through the phase-selected integer op vs the scalar golden;
         *    stage 1 just matched the cargo, so a mismatch here sits on the
         *    integer ALU face. Results double-stored back-to-back. */
        {
            const uint64x2_t t = rot_op_vec(got_flipped, load_vec(src2), phase);
            vst1q_u64(&temp[0], t);
            vst1q_u64(&results[0], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[j]) {
                    report_fail_msg("%s: ROT-ALU miscompare round=%zu slot=%zu "
                                    "phase=%d (read-back cargo matched golden — "
                                    "corruption on the integer ALU face "
                                    "vaddq/veorq/vandq/vorrq) got=0x%016lx want=0x%016lx",
                                    test->id, round, want_slot, phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[j]);
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

DECLARE_TEST(cascade_tls_chase, "sequence-1 x sequence-2 cascade (0203_test family variant V6): the two highest-frequency victim shapes chained head-to-tail — the TLS name-tag read (mrs-addressed thread block, house-pinned 128-bit load, its read-back playing the role thread_num played for the six-SIGSEGV victims) feeds DIRECTLY into the champion chain (the read-back picks the table entry, the entry composes the address, the NEON fetch collects the cargo) — a corrupted TLS read-back propagates THREE hops before surfacing, and the triage message carries the whole chain (want/got TLS, folded slot) for layered attribution: tls want!=got blames the sequence-1 leg, a clean TLS read-back blames the sequence-2 table/compose leg; stage-1 ZERO/WRONG-SLOT/GARBAGE triage against the all-slots shadow + stage-2 ROT-ALU face vs pure-scalar #373 golden + dead load at round top + back-to-back double store; house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), fresh random TLS data every round, NEON cargo; cascade boundary disclosed: the TLS read-back is consumed by the chain, not pre-compared — attribution is by the chain values in the message; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = cascade_tls_chase_init,
    .test_run = cascade_tls_chase_run,
    .test_cleanup = cascade_tls_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
