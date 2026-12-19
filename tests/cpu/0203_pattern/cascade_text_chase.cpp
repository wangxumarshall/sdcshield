/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b cascade_text_chase
 * @parblock
 * Sequence-3 x sequence-2 cascade (0203_test family, variant V7 —
 * 2026-12-04).
 *
 * The bulletin-board shape (the 10-29 vprintk autopsy: five
 * registers mid-broadcast, each holding one slice of the watchdog
 * text) feeding the champion chain: the round's five-q text
 * broadcast (ldp q,q + ldp q,q + ldr q — the NEON-era five-register
 * parallel copy, 80 bytes of fresh random data standing in for the
 * watchdog text) is READ BACK and its FIRST lane picks the table
 * entry — the text IS the index (the crash-point shape: whatever
 * the broadcast collected gets consumed as a pointer/index). The
 * entry's offset composes the address, the NEON fetch collects the
 * cargo: a corrupted broadcast propagates through the whole chain
 * before it surfaces.
 *
 * Layered attribution (the V6 mechanism inherited): the message
 * carries want_text/got_text (the first lane) — when the broadcast
 * read-back differs from the write-time text the corruption sits
 * on the sequence-3 face (the broadcast leg); a clean broadcast
 * blames the sequence-2 table/compose legs.
 *
 * The text is rewritten every round through normal C++ stores; the
 * READ-BACK is the house-pinned pair/single loads. Detection
 * machinery inherited: stage-1 ZERO / WRONG-SLOT / GARBAGE triage vs
 * the all-slots shadow, stage-2 ROT-ALU vs pure-scalar golden
 * (#373), dead load at round top, back-to-back double store. House
 * pins only, C++ structure, random data, NEON cargo — the user's
 * 2026-12-04 directives.
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — a crash, not a miscompare,
 * exactly as it was for its victims (addr_shadow_chase holds that
 * face).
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
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;  /* 0x3F00 */
static constexpr uint64_t SLOT_MASK   = SLOTS - 1;    /* the text lane's slot picker */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */

#if defined(__aarch64__)
namespace {
/* house pins: single-instruction forms pinned, registers free */
static inline void load_pair(uint64x2_t &a, uint64x2_t &b, const void *addr) {
    __asm__ volatile ("ldp %q0, %q1, [%2]" : "=w"(a), "=w"(b) : "r"(addr) : "memory");
}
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

static int cascade_text_chase_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int cascade_text_chase_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int cascade_text_chase_run(struct test *test, int cpu)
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

    /* the bulletin-board text: 80 bytes = five q registers' worth */
    std::vector<uint64_t> text(10);
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. broadcast: five fresh random q's of text written to the board
         *    (the C++ stores take normal addresses); the write-time first
         *    lane pre-knows the intended slot. */
        uint64_t want_text[10];
        for (size_t i = 0; i < 10; ++i) {
            want_text[i] = random64();
            text[i] = want_text[i];
        }
        const size_t want_slot = (size_t)(want_text[0] & SLOT_MASK);

        /* 2. fresh random cargo + second source + scalar golden at the
         *    intended slot + shadow sync */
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

        /* 4. leg-0 (sequence 3) — the five-q broadcast read-back: the crash-
         *    point shape, 80 bytes collected through five registers in
         *    parallel, then consumed as an index. NOT pre-compared. */
        uint64x2_t q0, q1, q2, q3, q4;
        load_pair(q0, q1, text.data());
        load_pair(q2, q3, text.data() + 4);
        q4 = load_vec(text.data() + 8);
        uint64_t got_text[10];
        memcpy(got_text, &q0, 16); memcpy(got_text + 2, &q1, 16);
        memcpy(got_text + 4, &q2, 16); memcpy(got_text + 6, &q3, 16);
        memcpy(got_text + 8, &q4, 16);
#ifdef INJ1    /* the broadcast leg corrupted: one bit flipped on the picker lane */
        got_text[0] ^= 1;
#endif
        const size_t got_slot = (size_t)(got_text[0] & SLOT_MASK);

        /* 5. legs 1..2 (sequence 2) — the broadcast text picks the table entry. */
        uint64_t off_use = load_u64(&tbl[got_slot]) & OFFSET_MASK;
#ifdef INJ5    /* the table leg corrupted: folded onto the adjacent slot */
        off_use = ((want_slot + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 6. leg-3 (sequence 2) — the NEON cargo fetch at the composed address. */
        const uint64x2_t got = load_vec(base + (off_use + CARGO_OFF) / 8);
        uint64_t back[2];
        memcpy(back, &got, sizeof(back));
#ifdef INJ2    /* leg-3 cargo zeroed */
        back[0] = 0; back[1] = 0;
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        back[0] = 0xfeedfacecafebabeULL; back[1] = 0xdeadbeefdeadbeefULL;
#endif

        /* 7. stage 1 — byte-exact compare + triage with layered attribution:
         *    a broadcast read-back that differs from the write-time text blames
         *    the sequence-3 leg; a clean broadcast blames sequence-2. */
        if (back[0] != golden[0] || back[1] != golden[1]) {
            const bool text_bad = (got_text[0] != want_text[0]);
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: cascade text->chase NEON cargo miscompare "
                                "round=%zu want slot=%zu ZERO capture",
                                test->id, round, want_slot);
            } else {
                long hit_slot = -1;
                for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                    if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                        hit_slot = (long)j;
                }
                if (hit_slot >= 0)
                    report_fail_msg("%s: cascade text->chase NEON cargo miscompare "
                                    "round=%zu WRONG-SLOT capture (got matches "
                                    "slot=%ld cargo; want slot=%zu; text lane0 "
                                    "want=0x%016lx got=0x%016lx) — %s "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, want_slot,
                                    (unsigned long)want_text[0],
                                    (unsigned long)got_text[0],
                                    text_bad ? "corruption on the SEQUENCE-3 "
                                              "broadcast leg (text-as-index "
                                              "propagation)" :
                                              "corruption on the SEQUENCE-2 "
                                              "table/compose leg (broadcast clean)",
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: cascade text->chase NEON cargo miscompare "
                                    "round=%zu slot=%zu got=0x%016lx%016lx "
                                    "want=0x%016lx%016lx — GARBAGE (in-flight raw "
                                    "corruption on the pinned leg-3 NEON load; text "
                                    "lane0 want=0x%016lx got=0x%016lx)",
                                    test->id, round, want_slot,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0],
                                    (unsigned long)want_text[0],
                                    (unsigned long)got_text[0]);
            }
            return EXIT_FAILURE;
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        const uint64x2_t got_flipped = veorq_u64(got, vdupq_n_u64(1));
#else
        const uint64x2_t got_flipped = got;
#endif

        /* 8. stage 2 — rotating-ALU face; results double-stored. */
        {
            const uint64x2_t t = rot_op_vec(got_flipped, load_vec(src2), phase);
            vst1q_u64(&temp[0], t);
            vst1q_u64(&results[0], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            if (lanes[0] != golden_op[0] || lanes[1] != golden_op[1]) {
                report_fail_msg("%s: ROT-ALU miscompare round=%zu slot=%zu "
                                "phase=%d got=0x%016lx%016lx want=0x%016lx%016lx",
                                test->id, round, want_slot, phase,
                                (unsigned long)lanes[1], (unsigned long)lanes[0],
                                (unsigned long)golden_op[1],
                                (unsigned long)golden_op[0]);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

DECLARE_TEST(cascade_text_chase, "sequence-3 x sequence-2 cascade, text-as-index (0203_test family variant V7): the bulletin-board shape (the 10-29 vprintk autopsy — five registers mid-broadcast) feeding the champion chain — the round's five-q text broadcast (ldp q,q + ldp q,q + ldr q, the NEON-era five-register parallel copy, 80 bytes of fresh random data standing in for the watchdog text) is read back and its FIRST lane picks the table entry: the text IS the index, the crash-point shape (whatever the broadcast collected gets consumed as a pointer/index); the entry composes the address, the NEON fetch collects the cargo — a corrupted broadcast propagates through the whole chain before it surfaces; layered attribution (the V6 mechanism): the message carries want/got text lane0 — a differing read-back blames the sequence-3 broadcast leg, a clean broadcast blames the sequence-2 table/compose legs; stage-1 ZERO/WRONG-SLOT/GARBAGE triage vs the all-slots shadow + stage-2 ROT-ALU vs pure-scalar #373 golden + dead load at round top + back-to-back double store; house pins (single ldp q,q / ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; broadcast boundary disclosed: the read-back is consumed by the chain, not pre-compared — attribution is by the chain values in the message; post-mask composed-address corruption remains a wild-address crash (addr_shadow_chase holds that face)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = cascade_text_chase_init,
    .test_run = cascade_text_chase_run,
    .test_cleanup = cascade_text_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
