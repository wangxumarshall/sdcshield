/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_mlp_pc2 / chase_neon_mlp_pc4 / chase_neon_mlp_pc8
 * @parblock
 * Per-core replicated multi-ring dependent-chain chase (0203 batch-2
 * item 2.1 — the measured-concurrency fix, 2026-12-13).
 *
 * MEASURED DEFECT (node72 12-12): the shared-table mlp battery runs
 * load ~48 vs ~130 for the flood batteries at 126-core saturation —
 * the all-core firing condition ("lambda = 0.018/s, all-core
 * concurrency required") is directly weakened when the fleet needs it
 * most, on lesion regression.  Fix: EVERY worker owns its own FULL
 * copy of the machinery — chase table, sparse cargo region, shadow,
 * scratch, temp/results — as function-local std::vector storage
 * (per-thread allocation, NUMA-local by first touch).  Per-core
 * in-flight depth is preserved (K rings per worker), and 126-thread
 * concurrency is restored: the fleet's effective outstanding-load
 * count is now K x workers.
 *
 * The K-ring machinery is inherited VERBATIM from chase_neon_mlp
 * (PHASE A: K back-to-back leg-1 table loads all issued none
 * consumed; PHASE B: K address computes + K leg-3 NEON cargo fetches,
 * each waiting only on its own ring; stage-1 ZERO/WRONG-SLOT/GARBAGE
 * triage with ring attribution; stage-2 ROT-ALU face vs pure-scalar
 * golden; dead load at round top; back-to-back double store) — only
 * the OWNERSHIP changed.  The original chase_neon_mlp_k{2,4,8} stay
 * in the tree as the shared-table control arm: an A/B of load level
 * between the two chassis is itself the fix's measurement.
 *
 * Batch-2 common addition: every fail message embeds the round's seed
 * (seed=<engine>:<state>, via random_format_seed()) — BETA single-line
 * compact yaml entries carry no per-test state, and the batch-1
 * post-hoc replay had no -s anchor; with the seed in the message line
 * the morning verdict can copy-paste the replay directly.
 *
 * Per the family directives: rowmajor house pins (single "ldr %q0,
 * [%1]" / "ldr %0, [%1]" asm volatile forms, compiler-allocated
 * registers, zero literal register numbers), NEON cargo
 * (uint64x2_t), random data (framework RNG).
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform and
 * dereferences a wild address — that fault mode is a crash, not a
 * miscompare, exactly as it was for its victims.
 * @endparblock
 */

#include <sandstone.h>

#include "sandstone_p.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t SLOT_STRIDE = 256;     /* sparse layout (sd_rq-geometry flavor) */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;
static constexpr size_t   SCRATCH_VECS = 8;
static constexpr size_t   MAX_REDRAW   = 100;

#if defined(__aarch64__)
namespace {
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}
static inline uint64_t load_u64(const void *addr) {
    uint64_t res;
    __asm__ volatile ("ldr %0, [%1]" : "=r" (res) : "r" (addr) : "memory");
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

template <size_t K>
static int chase_neon_mlp_pc_run_impl(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

    /* THE BATCH-2 FIX: the ENTIRE machinery is function-local — every
     * worker thread owns its own copy (per-thread allocation, first-touch
     * NUMA-local).  Nothing is shared but the RNG stream. */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * SLOT_STRIDE);

    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL);
    std::vector<uint64_t> temp(K * 2);
    std::vector<uint64_t> results(K * 2);

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);

        /* 1. draw K DISTINCT slots (rejection redraw) + per-ring goldens */
        uint64_t want_idx[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                const uint64_t d = random64() % SLOTS;
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_idx[j] == d);
                if (!dup) {
                    want_idx[k] = d;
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
            memcpy(base + (want_idx[k] * SLOT_STRIDE + CARGO_OFF) / 8, golden[k], 16);
            memcpy(&shadow[want_idx[k] * 2], golden[k], 16);
        }

        /* 2. dead load at the top — result unused */
        (void)load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);

        /* 3. PHASE A — K back-to-back leg-1 table loads, none consumed */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;

#ifdef INJ1    /* leg-1 folded onto the adjacent slot — WRONG-SLOT arm */
        off[0] = ((want_idx[0] + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 4. PHASE B — K leg-2 computes + K leg-3 NEON cargo fetches */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);

#ifdef INJ2    /* leg-3 cargo zeroed — ZERO arm */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif

        /* 5. stage 1 — per-ring LSU face with seed embedded (batch-2) */
        const std::string seed_s = random_format_seed();
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: K=%zu(per-core) ring=%zu cargo "
                                    "miscompare round=%zu slot=%zu ZERO capture "
                                    "seed=%s",
                                    test->id, K, k, round, (size_t)want_idx[k],
                                    seed_s.c_str());
                } else {
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: K=%zu(per-core) ring=%zu cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "seed=%s",
                                        test->id, K, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0],
                                        seed_s.c_str());
                    else
                        report_fail_msg("%s: K=%zu(per-core) ring=%zu cargo "
                                        "miscompare round=%zu slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on "
                                        "the pinned leg-3 NEON load) seed=%s",
                                        test->id, K, k, round, (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0],
                                        seed_s.c_str());
                }
                return EXIT_FAILURE;
            }
        }

        /* 6. stage 2 — per-ring ROT-ALU face vs scalar golden */
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: K=%zu(per-core) ring=%zu ROT-ALU "
                                    "miscompare round=%zu phase=%d got=0x%016lx "
                                    "want=0x%016lx seed=%s",
                                    test->id, K, k, round, phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[k][j],
                                    random_format_seed().c_str());
                    return EXIT_FAILURE;
                }
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_mlp_pc_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int chase_neon_mlp_pc_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int chase_neon_mlp_pc2_run(struct test *test, int cpu)
{ return chase_neon_mlp_pc_run_impl<2>(test, cpu); }
static int chase_neon_mlp_pc4_run(struct test *test, int cpu)
{ return chase_neon_mlp_pc_run_impl<4>(test, cpu); }
static int chase_neon_mlp_pc8_run(struct test *test, int cpu)
{ return chase_neon_mlp_pc_run_impl<8>(test, cpu); }

DECLARE_TEST(chase_neon_mlp_pc2, "per-core replicated multi-ring dependent-chain chase, K=2 (batch-2 item 2.1, the measured-concurrency fix): the shared-table mlp battery measured load ~48 vs ~130 for flood batteries at 126-core saturation — the all-core firing condition is directly weakened on lesion regression; this variant gives EVERY worker its own full copy of the machinery (chase table, cargo region, shadow, scratch — function-local vectors, first-touch NUMA-local), per-core in-flight depth preserved (K rings per worker) with 126-thread concurrency restored: effective outstanding-load count is now K x workers; the K-ring machinery is inherited VERBATIM from chase_neon_mlp (PHASE A K back-to-back leg-1 loads none consumed, PHASE B K leg-3 NEON fetches on own ring, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU face, dead load, double store) — only OWNERSHIP changed; every fail message embeds the round's seed (batch-2 common addition — BETA compact entries carry no per-test state, the seed line closes the -s replay loop); the original chase_neon_mlp_k{2,4,8} stay as the shared-table control arm; house pins, random data, NEON cargo; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_pc_init,
    .test_run = chase_neon_mlp_pc2_run,
    .test_cleanup = chase_neon_mlp_pc_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_mlp_pc4, "per-core replicated multi-ring dependent-chain chase, K=4 (batch-2 item 2.1, the measured-concurrency fix): the shared-table mlp battery measured load ~48 vs ~130 for flood batteries at 126-core saturation — the all-core firing condition is directly weakened on lesion regression; this variant gives EVERY worker its own full copy of the machinery (chase table, cargo region, shadow, scratch — function-local vectors, first-touch NUMA-local), per-core in-flight depth preserved (K rings per worker) with 126-thread concurrency restored: effective outstanding-load count is now K x workers; the K-ring machinery is inherited VERBATIM from chase_neon_mlp (PHASE A K back-to-back leg-1 loads none consumed, PHASE B K leg-3 NEON fetches on own ring, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU face, dead load, double store) — only OWNERSHIP changed; every fail message embeds the round's seed (batch-2 common addition — BETA compact entries carry no per-test state, the seed line closes the -s replay loop); the original chase_neon_mlp_k{2,4,8} stay as the shared-table control arm; house pins, random data, NEON cargo; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_pc_init,
    .test_run = chase_neon_mlp_pc4_run,
    .test_cleanup = chase_neon_mlp_pc_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(chase_neon_mlp_pc8, "per-core replicated multi-ring dependent-chain chase, K=8 (batch-2 item 2.1, the measured-concurrency fix): the shared-table mlp battery measured load ~48 vs ~130 for flood batteries at 126-core saturation — the all-core firing condition is directly weakened on lesion regression; this variant gives EVERY worker its own full copy of the machinery (chase table, cargo region, shadow, scratch — function-local vectors, first-touch NUMA-local), per-core in-flight depth preserved (K rings per worker) with 126-thread concurrency restored: effective outstanding-load count is now K x workers; the K-ring machinery is inherited VERBATIM from chase_neon_mlp (PHASE A K back-to-back leg-1 loads none consumed, PHASE B K leg-3 NEON fetches on own ring, stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution, stage-2 ROT-ALU face, dead load, double store) — only OWNERSHIP changed; every fail message embeds the round's seed (batch-2 common addition — BETA compact entries carry no per-test state, the seed line closes the -s replay loop); the original chase_neon_mlp_k{2,4,8} stay as the shared-table control arm; house pins, random data, NEON cargo; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_mlp_pc_init,
    .test_run = chase_neon_mlp_pc8_run,
    .test_cleanup = chase_neon_mlp_pc_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
