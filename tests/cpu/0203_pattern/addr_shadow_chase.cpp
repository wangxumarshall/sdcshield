/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b addr_shadow_chase / addr_wild_chase
 * @parblock
 * Composed-address divergence face (0203_test family, variant V11 —
 * 2026-12-04).
 *
 * The family's disclosed blind spot: a corruption striking the
 * composed address AFTER the bounding mask escapes the transform and
 * dereferences a wild address — that fault mode is a CRASH, not a
 * miscompare, exactly as it was for this machine's victims (the
 * 10-30 bit48 ghost address). This battery builds the missing
 * detection face as a two-arm contrast in ONE file:
 *
 *   addr_shadow_chase (the instrumented arm): before the leg-3 fetch
 *     dereferences anything, the composed address is byte-compared
 *     against a pure-C shadow compose (base + want_slot's offset +
 *     CARGO_OFF) — a corrupted post-mask compose surfaces as an
 *     ADDRESS miscompare (got vs want pointer in the message) and
 *     the run stops clean, no crash;
 *
 *   addr_wild_chase (the faithful arm): the identical chain with NO
 *     address pre-compare — a corrupted compose dereferences the
 *     wild address and the process dies exactly as its victims did.
 *     This arm's red is a SIGNAL, not a message.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" asm volatile
 * forms, "=w"/"=r" compiler-allocated registers, zero literal
 * register numbers), NEON cargo (uint64x2_t), fully random data.
 *
 * Detection machinery inherited: stage-1 ZERO/WRONG-SLOT/GARBAGE
 * triage vs the all-slots shadow, stage-2 ROT-ALU vs pure-scalar
 * golden (#373), dead load at round top, back-to-back double store.
 *
 * Honest boundary: the shadow arm only catches composes that
 * diverge from the shadow BEFORE the dereference — a corruption
 * that strikes the address register after the compare but before
 * the load's AGU use is still the wild arm's territory. The two
 * arms share one source file and differ by exactly the pre-compare.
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

static int addr_chase_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int addr_chase_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

/* the two arms share one body; SHADOW selects the pre-compare */
template <bool SHADOW>
static int addr_chase_run_impl(struct test *test, int cpu)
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

        /* 1. draw the slot, fresh golden, second source, scalar golden */
        const size_t want_slot = (size_t)(random64() % SLOTS);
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

        /* 2. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 3. legs 1+2 — the table read and the address compose. The
         *    compose result is materialized as a pointer (the C++
         *    expression base + (off + CARGO_OFF)/8 — exactly what the
         *    victims' legs computed). */
        const uint64_t off = load_u64(&tbl[want_slot]) & OFFSET_MASK;
        uint64_t *const composed = base + (off + CARGO_OFF) / 8;
#ifdef INJ1    /* the post-mask compose corrupted: a high bit flipped on
                * the pointer — the 10-30 bit48 ghost-address shape */
        uint64_t *const composed_bad =
            (uint64_t *)((uintptr_t)composed ^ (1ull << 48));
        uint64_t *const fetch = composed_bad;
#else
        uint64_t *const fetch = composed;
#endif

        /* 4. THE SHADOW ARM'S FACE — byte-compare the composed address
         *    against the pure-C shadow compose BEFORE dereferencing:
         *    a wild address surfaces as an ADDRESS miscompare, not a
         *    crash. The faithful arm skips this compare entirely. */
        if (SHADOW) {
            uint64_t *const want_addr = base + (want_slot * SLOT_STRIDE + CARGO_OFF) / 8;
            if (fetch != want_addr) {
                report_fail_msg("%s: composed-address divergence round=%zu "
                                "want slot=%zu — the post-mask compose went wild "
                                "(got=0x%llx want=0x%llx) — the faithful arm "
                                "(addr_wild_chase) would CRASH here, this arm "
                                "reports it clean",
                                test->id, round, want_slot,
                                (unsigned long long)(uintptr_t)fetch,
                                (unsigned long long)(uintptr_t)want_addr);
                return EXIT_FAILURE;
            }
        }

        /* 5. leg-3 — the NEON cargo fetch at the (verified) address. */
        const uint64x2_t got = load_vec(fetch);
        uint64_t back[2];
        memcpy(back, &got, sizeof(back));
#ifdef INJ2    /* leg-3 cargo zeroed */
        back[0] = 0; back[1] = 0;
#endif

        /* 6. stage 1 — byte-exact compare + triage */
        if (back[0] != golden[0] || back[1] != golden[1]) {
            if (back[0] == 0 && back[1] == 0) {
                report_fail_msg("%s: NEON cargo miscompare round=%zu slot=%zu "
                                "ZERO capture", test->id, round, want_slot);
            } else {
                long hit_slot = -1;
                for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                    if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                        hit_slot = (long)j;
                }
                if (hit_slot >= 0)
                    report_fail_msg("%s: NEON cargo miscompare round=%zu WRONG-SLOT "
                                    "capture (got matches slot=%ld cargo; want "
                                    "slot=%zu) got=0x%016lx%016lx want=0x%016lx%016lx",
                                    test->id, round, hit_slot, want_slot,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[1], (unsigned long)golden[0]);
                else
                    report_fail_msg("%s: NEON cargo miscompare round=%zu slot=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx "
                                    "— GARBAGE (in-flight raw corruption on the "
                                    "pinned leg-3 NEON load)",
                                    test->id, round, want_slot,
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

        /* 7. stage 2 — rotating-ALU face; results double-stored. */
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

static int addr_shadow_chase_run(struct test *test, int cpu)
{ return addr_chase_run_impl<true>(test, cpu); }
static int addr_wild_chase_run(struct test *test, int cpu)
{ return addr_chase_run_impl<false>(test, cpu); }

DECLARE_TEST(addr_shadow_chase, "composed-address divergence face, instrumented arm (0203_test family variant V11): the family's disclosed blind spot — a corruption striking the composed address AFTER the bounding mask dereferences a wild address and CRASHES (the 10-30 bit48 ghost address), exactly as it did for its victims — instrumented here: the composed pointer is byte-compared against a pure-C shadow compose (base + want slot's offset + CARGO_OFF) BEFORE the leg-3 fetch dereferences anything, so a wild compose surfaces as an ADDRESS miscompare with got/want pointers in the message and a clean stop; stage-1 ZERO/WRONG-SLOT/GARBAGE triage + stage-2 ROT-ALU vs pure-scalar #373 golden + dead load + double store; house pins, random data, NEON cargo; honest boundary: only composes diverging before the dereference are caught — after the compare the wild arm's territory resumes")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = addr_chase_init,
    .test_run = addr_shadow_chase_run,
    .test_cleanup = addr_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(addr_wild_chase, "composed-address divergence face, faithful arm (0203_test family variant V11): the identical chain as addr_shadow_chase with NO address pre-compare — a corrupted post-mask compose dereferences the wild address and the process dies EXACTLY as this machine's victims did (the 10-30 bit48 ghost address, ESR level0 fault); this arm's red is a SIGNAL, not a message — it exists to keep the faithful death shape under soak alongside the instrumented arm; stage-1/stage-2 faces unchanged for the corruptions that survive to the compare; house pins, random data, NEON cargo; the two arms share one source and differ by exactly the pre-compare")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = addr_chase_init,
    .test_run = addr_wild_chase_run,
    .test_cleanup = addr_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
