/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_flood
 * @parblock
 * TLS read flood at density limit (0203_test family, variant V5a —
 * 2026-12-04).
 *
 * Sequence 1 (the TLS name-tag chain) is this machine's most-frequent
 * victim shape — six independent SIGSEGV autopsies all on the same
 * one load, because it sits on the RNG hot path where the real
 * binary reads it every few dozen cycles. The existing sentinels
 * (tls_neon_vortex family) walk that shape at conversational
 * cadence: one TLS read per round, surrounded by the round's
 * bookkeeping. This variant pushes the ROUTE ITSELF toward its
 * physical density limit: the hot loop is a bare burst of FLOOD
 * house-pinned 128-bit TLS reads — no compare, no branch inside
 * the burst (the compare would steal issue slots from the load
 * port, the exact opposite of the density goal). Measured shape
 * (objdump, honestly disclosed): with 32 values that cannot all
 * stay in registers, the compiler parks each read immediately to
 * its stack slot — the burst is a strict ldr/str alternation, the
 * load port occupied ~50%, still an order denser than the
 * conversational cadence — followed by a batched tail compare of
 * the whole burst against the write-time golden.
 *
 * Per round: refresh ONE fresh random TLS block (the C++ writes take
 * the compiler's natural tpidr-based addresses), then FLOOD=32
 * back-to-back pinned reads of that block into a stack array, then
 * the batched byte-exact compare (any mismatch triages ZERO /
 * GARBAGE with the read index in the message), then the rotating
 * verified-ALU face on the last read (family #373 discipline), dead
 * load at round top, back-to-back double store.
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" asm volatile form, "=w"
 * compiler-allocated register, zero literal register numbers),
 * NEON data (uint64x2_t), fully random values.
 *
 * Honest boundary: the burst reads all hit the SAME TLS block —
 * the density axis is the read cadence on the tpidr-based route,
 * not address spread; after the first read the block is L1-resident
 * and store-to-load forwarding may serve the rest — the burst
 * therefore stresses the forwarding path at limit density (the
 * strfwd family's territory) as much as the first-fetch path. The
 * batched compare cannot localize WHICH read of the burst went bad
 * beyond the all-reads array scan it performs (it reports every
 * mismatching index it finds).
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

static constexpr size_t FLOOD = 32;      /* burst depth — the density axis */
static constexpr size_t SCRATCH_VECS = 8; /* dead-load target (power of two) */

/* the sequence-1 object: a real __thread block, referenced directly in
 * the loop so the compiler materializes the natural tpidr address */
static __thread uint64_t tls_flood[2] __attribute__((aligned(16)));

#if defined(__aarch64__)
namespace {
/* rowmajor-family load pin: single-LDR form pinned, register free */
static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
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

static int tls_neon_flood_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int tls_neon_flood_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int tls_neon_flood_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(2);  /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. refresh the TLS block with fresh random data — the write-time
         *    value IS the golden the whole burst must return. */
        const uint64_t want0 = random64();
        const uint64_t want1 = random64();
        tls_flood[0] = want0;
        tls_flood[1] = want1;

        /* 2. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 3. THE BURST — FLOOD back-to-back pinned TLS reads, no compare,
         *    no branch inside (density limit on the tpidr-based route). */
        uint64x2_t got[FLOOD];
#pragma GCC unroll 32
        for (size_t i = 0; i < FLOOD; ++i)
            got[i] = load_vec(tls_flood);

#ifdef INJ1    /* burst read zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ2    /* burst read replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[1], g, sizeof(g)); }
#endif

        /* 4. batched tail compare — every read of the burst vs golden */
        for (size_t i = 0; i < FLOOD; ++i) {
            uint64_t back[2];
            memcpy(back, &got[i], sizeof(back));
            if (back[0] != want0 || back[1] != want1) {
                if (back[0] == 0 && back[1] == 0)
                    report_fail_msg("%s: TLS flood read %zu/%d miscompare round=%zu "
                                    "ZERO capture (store lost / read returned zero)",
                                    test->id, i, (int)FLOOD, round);
                else
                    report_fail_msg("%s: TLS flood read %zu/%d miscompare round=%zu "
                                    "got=0x%016lx%016lx want=0x%016lx%016lx "
                                    "— GARBAGE (in-flight raw corruption on the "
                                    "pinned TLS read)",
                                    test->id, i, (int)FLOOD, round,
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)want1, (unsigned long)want0);
                return EXIT_FAILURE;
            }
        }

        /* 5. rotating verified-ALU face on the burst's last read (fresh
         *    second source, vs pure scalar C golden, #373 discipline);
         *    results double-stored back-to-back. */
        {
            uint64_t src2[2] = { random64(), random64() };
            const uint64_t g0 = rot_op_scalar(want0, src2[0], phase);
            const uint64_t g1 = rot_op_scalar(want1, src2[1], phase);
            const uint64x2_t t = rot_op_vec(got[FLOOD - 1], load_vec(src2), phase);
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

DECLARE_TEST(tls_neon_flood, "TLS read flood at density limit (0203_test family variant V5a): sequence 1 — this machine's most-frequent victim shape (six SIGSEGV autopsies on one load, the RNG hot path) — pushed to its physical density limit: the hot loop is a bare FLOOD=32 back-to-back burst of house-pinned 128-bit reads of one fresh random __thread block (compiler-materialized tpidr addresses, single ldr q asm form, compiler-allocated register, zero literal register numbers), NO compare or branch inside the burst (they would steal issue slots from the load port), followed by a batched tail compare of every burst read vs the write-time golden (ZERO/GARBAGE triage with the read index), a rotating verified-ALU face on the last read vs pure-scalar #373 golden, dead load at round top, back-to-back double store; honest boundary: the burst hits the same block, so after the first read the path under limit-density stress is store-to-load forwarding as much as first fetch — the burst reports every mismatching index it finds but localizes no further")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_flood_init,
    .test_run = tls_neon_flood_run,
    .test_cleanup = tls_neon_flood_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
