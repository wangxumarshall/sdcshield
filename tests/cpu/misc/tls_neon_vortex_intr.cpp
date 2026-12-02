/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b tls_neon_vortex_intr
 * @parblock
 * TLS vortex sentinel, rowmajor-family load encoding (2026-12-02, user
 * directive series).
 *
 * Encoding evolution, stated honestly: born as the pure-intrinsics twin
 * of tls_neon_vortex (one empty asm compiler fence); after the full
 * 6x1h zero-hit soak (run-logs/intr_vortex_6x1h_20261202-1513) the
 * user's escalation directive converted the window to the rowmajor
 * family style — "pin the instruction form, free the registers" (the
 * neon_rot_ldr_at_top lineage: 2026-11-01 hit on this machine, ttf
 * 8.9s; 0102 fp64_dump champion). Every window load is now the house
 * load_vec pin:
 *
 *     asm volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory")
 *
 * — single-LDR form pinned, q register compiler-allocated ("=w"), zero
 * literal register numbers. The compiler fence is GONE: asm-volatile
 * loads are opaque, so the read-back cannot be compile-time-forwarded
 * and the TLS store cannot be eliminated. The crash-point ADDRESSING
 * stays compiler-natural (direct __thread array references materialize
 * the tpidr-based address; the asm loads through that register), so
 * the six-SIGSEGV crash-point access class survives the conversion.
 *
 * Rowmicroarchitecture context grafted per the user's directive:
 *   - dead load at the top of every round (scratch buffer, result
 *     unused, asm-pinned against DCE — the family's 55-record
 *     signature);
 *   - rotating ALU as a VERIFIED compute face (new stage 2): the plain
 *     twin was a pure move with NO compute face — it could never see
 *     an ALU-plane fault. Stage 2 runs the read-back vectors through
 *     vaddq/veorq/vandq/vorrq (phase = round % 4) against a fresh
 *     random second source, compared lane-exact against a pure scalar
 *     C golden (issue #373). New triage arm: ROT-ALU;
 *   - back-to-back double store of the stage-2 results (temp +
 *     results buffers, store density; hot compare in-register);
 *   - alternating sweep order: NOT APPLICABLE — the TLS block is a
 *     single 32-byte unit, there is no sweep order to alternate
 *     (stated honestly; the random content and round phase still vary
 *     the round-to-round context).
 *
 * The crash lineage and detection machinery are unchanged: the
 * six-SIGSEGV crash-point pair (mrs tpidr_el0 + load from [tpidr+off],
 * AES RNG generateM128, CPU 31), store-to-load back-to-back on the
 * __thread block, stage-1 byte-exact golden compare with ZERO / STALE
 * / GARBAGE triage. In-flight corruption surfaces as a level-1
 * miscompare, never as a dangling-pointer SIGSEGV.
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

static constexpr size_t TLS_QWORDS = 4;   /* 32B = one NEON q pair (2 x 128-bit) */
static constexpr size_t SCRATCH_VECS = 8; /* dead-load target (power of two) */

/* 16B-aligned; referenced DIRECTLY inside the run loop so the compiler
 * materializes the tpidr-based TLS address naturally */
static __thread uint64_t tls_neon[TLS_QWORDS] __attribute__((aligned(16)));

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

static int tls_neon_vortex_intr_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int tls_neon_vortex_intr_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    std::vector<uint64_t> golden(TLS_QWORDS);
    std::vector<uint64_t> src2(TLS_QWORDS);      /* second random source (rot-ALU face) */
    std::vector<uint64_t> golden_op(TLS_QWORDS); /* scalar-recomputed rot-ALU golden (#373) */
    std::vector<uint64_t> prev(TLS_QWORDS);      /* previous round's block — stale triage */
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(TLS_QWORDS);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(TLS_QWORDS);  /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */
        /* fresh 32B pure-random block: write the TLS block + independent
         * golden + second source + scalar golden + last round's block */
        uint64_t cur[TLS_QWORDS];
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            cur[s] = random64();
            src2[s] = random64();
            golden_op[s] = rot_op_scalar(cur[s], src2[s], phase);
        }
        memcpy(tls_neon, cur, sizeof(cur));
        memcpy(golden.data(), cur, sizeof(cur));

        /* rowmajor signature: dead load at the top — result unused,
         * asm-pinned against DCE */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* pinned read-back: DIRECT __thread array references keep the
         * compiler-natural tpidr-based address computation; the load
         * itself is the pinned single-LDR form */
        const uint64x2_t r0 = load_vec(&tls_neon[0]);
        const uint64x2_t r1 = load_vec(&tls_neon[2]);

        /* stage 1 — LSU face: spill the read-back and compare against golden */
        const uint64x2_t rb[2] = { r0, r1 };
        uint64_t back[TLS_QWORDS];
        memcpy(back, rb, sizeof(back));
        for (size_t s = 0; s < TLS_QWORDS; ++s) {
            if (back[s] != golden[s]) {
                uint64_t got = back[s];
                if (got == 0)
                    report_fail_msg("%s: pinned-load TLS NEON random-block miscompare round=%zu slot=%zu "
                                    "ZERO capture",
                                    test->id, round, s);
                else if (round > 0 && got == prev[s])
                    report_fail_msg("%s: pinned-load TLS NEON random-block miscompare round=%zu slot=%zu STALE "
                                    "capture (got matches round=%zu golden — lost TLS store or aged read) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, s, round - 1,
                                    (unsigned long)got, (unsigned long)golden[s]);
                else
                    report_fail_msg("%s: pinned-load TLS NEON random-block miscompare round=%zu slot=%zu got=0x%016lx "
                                    "want=0x%016lx — GARBAGE (in-flight raw corruption on the compiler-addressed "
                                    "crash-point TLS load)",
                                    test->id, round, s, (unsigned long)got,
                                    (unsigned long)golden[s]);
                return EXIT_FAILURE;
            }
        }

        /* stage 2 — rotating-ALU face: the ACTUAL read-back vectors through
         * the phase-selected integer op vs the scalar golden; stage 1 just
         * matched the x's, so a mismatch here sits on the integer ALU face.
         * Results double-stored back-to-back (temp + results). */
        for (size_t k = 0; k < 2; ++k) {
            const uint64x2_t t = rot_op_vec(rb[k], load_vec(&src2[k * 2]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k * 2 + j]) {
                    report_fail_msg("%s: ROT-ALU miscompare round=%zu slot=%zu phase=%d (read-back x matched "
                                    "golden — corruption on the integer ALU face vaddq/veorq/vandq/vorrq) "
                                    "got=0x%016lx want=0x%016lx",
                                    test->id, round, k * 2 + j, phase,
                                    (unsigned long)lanes[j],
                                    (unsigned long)golden_op[k * 2 + j]);
                    return EXIT_FAILURE;
                }
            }
        }

        memcpy(prev.data(), cur, sizeof(cur));
        ++round;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int tls_neon_vortex_intr_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(tls_neon_vortex_intr, "TLS vortex sentinel, rowmajor-family pinned-load encoding (converted 2026-12-02 after the pure-intrinsics window soaked 6x1h zero-hit): the six-SIGSEGV crash-point TLS access kept compiler-addressed (direct __thread references, natural tpidr-based address) with the LOAD pinned as the house single-LDR form (q register compiler-allocated, zero literal register numbers), dead load at loop top (asm anti-DCE), rotating verified ALU face (read-back x fresh second source, vaddq/veorq/vandq/vorrq phase=round%4, vs pure-scalar #373 golden — the plain twin's FIRST compute face), back-to-back double store; stage-1 ZERO/STALE/GARBAGE triage unchanged + new ROT-ALU arm")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_vortex_intr_init,
    .test_run = tls_neon_vortex_intr_run,
    .test_cleanup = tls_neon_vortex_intr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
