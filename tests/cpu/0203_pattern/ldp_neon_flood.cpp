/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b ldp_neon_flood
 * @parblock
 * LDP dual-port return flood with ring write-back (0203_test family,
 * variant V5b — 2026-12-04).
 *
 * Sequence 3 (the bulletin-board chain — the 10-29 vprintk autopsy
 * caught five registers mid-broadcast, x9-x13 each holding one 8-byte
 * slice of the watchdog text) moved its text through MULTIPLE
 * registers in parallel. The NEON-era encoding of that shape is the
 * pair load: ONE instruction, TWO q registers, 256 bits through the
 * load-return ports at once. This battery floods that shape: a
 * burst of FLOOD=16 house-pinned `ldp %q0, %q1` pairs (32 registers,
 * 512 bits per burst) over a fresh random 32-byte source, no
 * compare or branch inside the burst, followed by the batched tail
 * compare — plus the bulletin-board's own write face: the source is
 * stored into a small ring buffer every round and read back a whole
 * round later against a pure-C shadow (a lost/corrupted store cannot
 * hide behind store-to-load forwarding at that distance), exactly
 * the sequence-3 copy-to-board-and-verify shape.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (the single "ldp %q0, %q1, [%2]" / "ldr %q0, [%1]" /
 * "str %q0, [%1]" asm volatile forms, "=w"/"=r" compiler-allocated
 * registers, zero literal register numbers), NEON data
 * (uint64x2_t), fully random values.
 *
 * Detection faces: burst read face (batched tail compare, ZERO /
 * GARBAGE triage with the read index), ring write face (next-round
 * read-back vs pure-C last_val shadow, ZERO / GARBAGE triage), and
 * the rotating verified-ALU face on the burst's last pair vs a pure
 * scalar C golden (#373 discipline). Dead load at round top,
 * back-to-back double store.
 *
 * Honest boundary: the burst reads hit the same 32-byte source, so
 * beyond the first pair the path under flood is store-to-load
 * forwarding as much as first fetch; the pair-load's own value
 * (512 bits per instruction pair-slot) is the axis, not address
 * spread.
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

static constexpr size_t FLOOD = 16;      /* pair-load burst depth (32 q registers) */
static constexpr size_t RING = 8;        /* write-back ring depth */
static constexpr size_t SCRATCH_VECS = 8; /* dead-load target (power of two) */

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
static inline void store_vec(void *addr, uint64x2_t v) {
    __asm__ volatile ("str %q0, [%1]" :: "w"(v), "r"(addr) : "memory");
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

static int ldp_neon_flood_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int ldp_neon_flood_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int ldp_neon_flood_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    /* the bulletin board: a small ring of 32-byte slots, 0x5A-poisoned at
     * birth, one initial round written + shadowed so round 0 reads back
     * something honest */
    std::vector<uint64_t> ring(RING * 4, 0x5A5A5A5A5A5A5A5AULL);
    std::vector<uint64_t> last_val(4, 0);   /* pure-C write-side golden */
    {
        uint64_t v[4] = { random64(), random64(), random64(), random64() };
        memcpy(ring.data(), v, sizeof(v));
        memcpy(last_val.data(), v, sizeof(v));
    }

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 0. WRITE-SIDE READ-BACK: verify the PREVIOUS round's board
         *    entry a full round later. */
        {
            const uint64x2_t back0 = load_vec(&ring[0]);
            const uint64x2_t back1 = load_vec(&ring[2]);
            uint64_t b[4];
            memcpy(b, &back0, 16); memcpy(b + 2, &back1, 16);
            for (size_t j = 0; j < 4; ++j) {
                if (b[j] != last_val[j]) {
                    if (b[j] == 0)
                        report_fail_msg("%s: board read-back word %zu miscompare "
                                        "round=%zu ZERO capture (store lost)",
                                        test->id, j, round);
                    else
                        report_fail_msg("%s: board read-back word %zu miscompare "
                                        "round=%zu got=0x%016lx want=0x%016lx "
                                        "— GARBAGE (corrupted pinned store or its "
                                        "read-back)",
                                        test->id, j, round,
                                        (unsigned long)b[j],
                                        (unsigned long)last_val[j]);
                    return EXIT_FAILURE;
                }
            }
        }

        /* 1. refresh the source with fresh random data — the write-time value
         *    IS the golden the whole burst must return. */
        uint64_t src[4];
        for (size_t j = 0; j < 4; ++j)
            src[j] = random64();
        const uint64x2_t w0 = (uint64x2_t){ src[0], src[1] };
        const uint64x2_t w1 = (uint64x2_t){ src[2], src[3] };

        /* 2. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 3. THE BURST — FLOOD back-to-back pinned PAIR loads (32 q
         *    registers, 512 bits per burst), no compare, no branch inside. */
        uint64x2_t got[FLOOD][2];
#pragma GCC unroll 16
        for (size_t i = 0; i < FLOOD; ++i)
            load_pair(got[i][0], got[i][1], src);

#ifdef INJ1    /* burst read zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0][0], &z, sizeof(z)); }
#endif
#ifdef INJ2    /* burst read replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[1][0], g, sizeof(g)); }
#endif

        /* 4. batched tail compare — every pair of the burst vs golden */
        for (size_t i = 0; i < FLOOD; ++i) {
            uint64_t b[4];
            memcpy(b, &got[i][0], 16); memcpy(b + 2, &got[i][1], 16);
            for (size_t j = 0; j < 4; ++j) {
                if (b[j] != src[j]) {
                    if (b[j] == 0)
                        report_fail_msg("%s: pair-load burst read %zu/%d word %zu "
                                        "miscompare round=%zu ZERO capture",
                                        test->id, i, (int)FLOOD, j, round);
                    else
                        report_fail_msg("%s: pair-load burst read %zu/%d word %zu "
                                        "miscompare round=%zu got=0x%016lx "
                                        "want=0x%016lx — GARBAGE (in-flight raw "
                                        "corruption on the pinned ldp pair load)",
                                        test->id, i, (int)FLOOD, j, round,
                                        (unsigned long)b[j], (unsigned long)src[j]);
                    return EXIT_FAILURE;
                }
            }
        }

        /* 5. the bulletin-board write face: store the fresh source into
         *    the ring (slot 0 of a tiny ring — the board is one entry),
         *    shadow-sync; the next round's step 0 verifies it. */
        store_vec(&ring[0], w0);
        store_vec(&ring[2], w1);
        memcpy(last_val.data(), src, sizeof(src));

#ifdef INJ3    /* the board store silently clobbered for the read-back face */
        {
            uint64_t bad[4] = { src[0] ^ 0x1, src[1], src[2], src[3] };
            store_vec(&ring[0], *(const uint64x2_t *)bad);
            memcpy(last_val.data(), src, sizeof(src));
        }
#endif

        /* 6. rotating verified-ALU face on the burst's last pair, vs pure
         *    scalar C golden (#373 discipline); results double-stored. */
        {
            uint64_t s2[2] = { random64(), random64() };
            const uint64_t g0 = rot_op_scalar(src[0], s2[0], phase);
            const uint64_t g1 = rot_op_scalar(src[1], s2[1], phase);
            const uint64x2_t t = rot_op_vec(got[FLOOD - 1][0], load_vec(s2), phase);
            vst1q_u64(&temp[0], t);
            vst1q_u64(&results[0], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            if (lanes[0] != g0 || lanes[1] != g1) {
                report_fail_msg("%s: ROT-ALU miscompare round=%zu phase=%d (burst "
                                "reads all matched golden — corruption on the integer "
                                "ALU face vaddq/veorq/vandq/vorrq) got=0x%016lx%016lx "
                                "want=0x%016lx%016lx",
                                test->id, round, phase,
                                (unsigned long)lanes[1], (unsigned long)lanes[0],
                                (unsigned long)g1, (unsigned long)g0);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

DECLARE_TEST(ldp_neon_flood, "LDP dual-port return flood with ring write-back (0203_test family variant V5b): sequence 3's five-registers-mid-broadcast shape (the 10-29 vprintk autopsy) in its NEON-era encoding — ONE instruction, TWO q registers, 256 bits through the load-return ports — flooded: a burst of FLOOD=16 house-pinned ldp %q0,%q1 pairs (32 q registers, 512 bits per burst) over a fresh random 32-byte source with no compare or branch inside, then a batched tail compare (ZERO/GARBAGE triage with read index); plus the bulletin-board's own write face: the source stored into a ring entry every round and read back a FULL ROUND later against a pure-C shadow (no store-to-load forwarding shelter at that distance) — the sequence-3 copy-to-board-and-verify shape; rotating verified-ALU face vs pure-scalar #373 golden, dead load at round top, back-to-back double store; house pins (single ldp q,q / ldr q / str q asm forms, compiler-allocated registers, zero literal register numbers), random data; honest boundary: the burst hits the same source, so beyond the first pair the flooded path is store-to-load forwarding as much as first fetch")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ldp_neon_flood_init,
    .test_run = ldp_neon_flood_run,
    .test_cleanup = ldp_neon_flood_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
