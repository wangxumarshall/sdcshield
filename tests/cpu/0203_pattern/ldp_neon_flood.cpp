/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b ldp_neon_flood
 * @test @b ldp_neon_flood_reread2
 * @test @b ldp_neon_flood_reread3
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
static constexpr uint64_t SCRATCH_POISON = 0x5A5A5A5A5A5A5A5AULL; /* write-never region's golden */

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
                    /* batch-1 directive B: CLEAN/DIRTY verdict — re-read the
                     * board memory fresh and compare against the pure-C shadow:
                     * memory clean + wrong registers = the read-back load was
                     * bitten in flight; memory dirty = the store path. */
                    const uint64x2_t vr0 = load_vec(&ring[0]);
                    const uint64x2_t vr1 = load_vec(&ring[2]);
                    uint64_t vr[4];
                    memcpy(vr, &vr0, 16);
                    memcpy(vr + 2, &vr1, 16);
                    const bool mem_clean = vr[0] == last_val[0] && vr[1] == last_val[1]
                                        && vr[2] == last_val[2] && vr[3] == last_val[3];
                    if (b[j] == 0)
                        report_fail_msg("%s: board read-back word %zu miscompare "
                                        "round=%zu ZERO capture (store lost) "
                                        "VERDICT: %s",
                                        test->id, j, round,
                                        mem_clean ? "CLEAN (memory re-read matches "
                                                     "shadow — in-flight read-back "
                                                     "corruption, hit2 locate signature)"
                                                  : "DIRTY (board memory differs from "
                                                     "shadow — store path)");
                    else
                        report_fail_msg("%s: board read-back word %zu miscompare "
                                        "round=%zu got=0x%016lx want=0x%016lx "
                                        "— GARBAGE (corrupted pinned store or its "
                                        "read-back) VERDICT: %s",
                                        test->id, j, round,
                                        (unsigned long)b[j],
                                        (unsigned long)last_val[j],
                                        mem_clean ? "CLEAN (memory re-read matches "
                                                     "shadow — in-flight read-back "
                                                     "corruption, hit2 locate signature)"
                                                  : "DIRTY (board memory differs from "
                                                     "shadow — store path)");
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

        /* 2. rowmajor signature: dead load at the top — batch-1 directive C:
         *    the value is no longer discarded; scratch is write-never so the
         *    birth poison is the golden. Instruction stream unchanged (same
         *    pinned ldr q, same slot), only the value's destination added. */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        uint64_t dead_l[2];
        memcpy(dead_l, &dead, sizeof(dead_l));
        if (dead_l[0] != SCRATCH_POISON || dead_l[1] != SCRATCH_POISON) {
            report_fail_msg("%s: dead load miscompare round=%zu got=0x%016lx%016lx "
                            "want=0x%016lx%016lx — the round-top pinned ldr q was "
                            "bitten in flight (batch-1 directive C)",
                            test->id, round,
                            (unsigned long)dead_l[1], (unsigned long)dead_l[0],
                            (unsigned long)SCRATCH_POISON, (unsigned long)SCRATCH_POISON);
            return EXIT_FAILURE;
        }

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

/* ---- batch-1 directive A: the multi-read deferred-final arm ----------------
 * The SAME 32-byte source is burst-loaded NR times with the FLOOD interposed
 * between consecutive bursts (pair loads over SCRATCH — a different region,
 * never the source under verification, so no forwarding confusion).  ONLY
 * the LAST burst is verified (the deferred-final gate); earlier bursts are
 * shadowed — the fail message carries the FIRST read's value, which answers
 * transient-vs-persistent: first-read clean + last wrong = the corruption
 * struck a later load in flight (single-shot); both wrong = persistent.
 * Verdict field (directive B): on fail, a fresh source re-read vs the
 * golden copy decides CLEAN (in-flight) / DIRTY (source/store path). */
#if defined(__aarch64__)
template <int NR>
static int ldp_flood_reread_run(struct test *test, int cpu)
{
    (void)cpu;
    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, SCRATCH_POISON); /* dead-load + flood target */
    std::vector<uint64_t> temp(2);
    std::vector<uint64_t> results(2);

    std::vector<uint64_t> ring(RING * 4, SCRATCH_POISON);
    std::vector<uint64_t> last_val(4, 0);
    {
        uint64_t v[4] = { random64(), random64(), random64(), random64() };
        memcpy(ring.data(), v, sizeof(v));
        memcpy(last_val.data(), v, sizeof(v));
    }

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);

        /* 0. board read-back with the batch-1 verdict field (directive B) */
        {
            const uint64x2_t back0 = load_vec(&ring[0]);
            const uint64x2_t back1 = load_vec(&ring[2]);
            uint64_t b[4];
            memcpy(b, &back0, 16); memcpy(b + 2, &back1, 16);
            for (size_t j = 0; j < 4; ++j) {
                if (b[j] != last_val[j]) {
                    const uint64x2_t vr0 = load_vec(&ring[0]);
                    const uint64x2_t vr1 = load_vec(&ring[2]);
                    uint64_t vr[4];
                    memcpy(vr, &vr0, 16); memcpy(vr + 2, &vr1, 16);
                    const bool mem_clean = vr[0] == last_val[0] && vr[1] == last_val[1]
                                        && vr[2] == last_val[2] && vr[3] == last_val[3];
                    report_fail_msg("%s: board read-back word %zu miscompare "
                                    "round=%zu got=0x%016lx want=0x%016lx "
                                    "VERDICT: %s",
                                    test->id, j, round,
                                    (unsigned long)b[j], (unsigned long)last_val[j],
                                    mem_clean ? "CLEAN (memory re-read matches shadow "
                                                 "— in-flight read-back corruption, "
                                                 "hit2 locate signature)"
                                              : "DIRTY (board memory differs from "
                                                 "shadow — store path)");
                    return EXIT_FAILURE;
                }
            }
        }

        /* 1. refresh the source + golden copy (directive B's baseline) */
        uint64_t src[4];
        uint64_t golden_copy[4];
        for (size_t j = 0; j < 4; ++j)
            src[j] = random64();
        memcpy(golden_copy, src, sizeof(src));
#ifdef INJ6    /* source memory clobbered after the snapshot — the DIRTY arm */
        src[0] ^= 0x1;
#endif

        /* 2. dead load at the top, value validated (directive C) */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        uint64_t dead_l[2];
        memcpy(dead_l, &dead, sizeof(dead_l));
#ifdef INJ5    /* the dead load bitten — the directive-C arm */
        dead_l[0] ^= 0x1;
#endif
        if (dead_l[0] != SCRATCH_POISON || dead_l[1] != SCRATCH_POISON) {
            report_fail_msg("%s: dead load miscompare round=%zu got=0x%016lx%016lx "
                            "want=0x%016lx%016lx — the round-top pinned ldr q was "
                            "bitten in flight (batch-1 directive C)",
                            test->id, round,
                            (unsigned long)dead_l[1], (unsigned long)dead_l[0],
                            (unsigned long)SCRATCH_POISON, (unsigned long)SCRATCH_POISON);
            return EXIT_FAILURE;
        }

        /* 3. burst read #0 (earliest) — SHADOWED, not compared */
        uint64_t first_read[4] = {0, 0, 0, 0};
        {
            uint64x2_t got0[FLOOD][2];
#pragma GCC unroll 16
            for (size_t i = 0; i < FLOOD; ++i)
                load_pair(got0[i][0], got0[i][1], src);
            memcpy(first_read, &got0[0][0], 16);   /* pair 0 as representative */
        }

        /* 4..NR-1: flood interpose + earlier bursts (shadowed); the LAST
         *    burst lands in got[][] and is the ONLY verified read. */
        uint64x2_t got[FLOOD][2];
        for (int r = 1; r < NR; ++r) {
            /* the flood interpose: FLOOD pair loads over SCRATCH — the
             * 32-q-register storm that pushes the source's re-reads far
             * apart (the "deferred" body). Never reads the source. */
            {
                uint64x2_t fl[FLOOD][2];
#pragma GCC unroll 16
                for (size_t i = 0; i < FLOOD; ++i)
                    load_pair(fl[i][0], fl[i][1], &scratch[(i & (SCRATCH_VECS - 1)) * 2]);
            }
            if (r == NR - 1) {
#pragma GCC unroll 16
                for (size_t i = 0; i < FLOOD; ++i)
                    load_pair(got[i][0], got[i][1], src);
            } else {
                uint64x2_t gotm[FLOOD][2];
#pragma GCC unroll 16
                for (size_t i = 0; i < FLOOD; ++i)
                    load_pair(gotm[i][0], gotm[i][1], src);
            }
        }

#ifdef INJ4    /* last burst's register value corrupted — the CLEAN arm */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[1][0], g, sizeof(g)); }
#endif

        /* 5. deferred-final gate: ONLY the last burst compared; earlier
         *    reads join the message as first-read evidence. Baseline = the
         *    golden snapshot, never the live src array — an INJ6-clobbered
         *    src would compare self-consistent against itself. */
        for (size_t i = 0; i < FLOOD; ++i) {
            uint64_t b[4];
            memcpy(b, &got[i][0], 16); memcpy(b + 2, &got[i][1], 16);
            for (size_t j = 0; j < 4; ++j) {
                if (b[j] != golden_copy[j]) {
                    /* verdict: fresh source re-read vs the golden copy */
                    const uint64x2_t sr0 = load_vec(&src[0]);
                    const uint64x2_t sr1 = load_vec(&src[2]);
                    uint64_t sre[4];
                    memcpy(sre, &sr0, 16); memcpy(sre + 2, &sr1, 16);
                    const bool mem_clean = sre[0] == golden_copy[0] && sre[1] == golden_copy[1]
                                        && sre[2] == golden_copy[2] && sre[3] == golden_copy[3];
                    report_fail_msg("%s: reread burst read %zu/%d word %zu miscompare "
                                    "round=%zu read#%d got=0x%016lx "
                                    "(末次 want=0x%016lx 首读=0x%016lx) "
                                    "VERDICT: %s — %s",
                                    test->id, i, (int)FLOOD, j, round, NR,
                                    (unsigned long)b[j], (unsigned long)golden_copy[j],
                                    (unsigned long)first_read[j],
                                    mem_clean ? "CLEAN (source memory re-read matches "
                                                 "golden copy)"
                                              : "DIRTY (source memory differs from "
                                                 "golden copy — source/store path)",
                                    (first_read[j] == golden_copy[j])
                                        ? "TRANSIENT: first read clean, last wrong — "
                                          "a later load was bitten in flight"
                                        : "PERSISTENT: both reads wrong");
                    return EXIT_FAILURE;
                }
            }
        }

        /* 6. board write face + shadow sync */
        store_vec(&ring[0], *(const uint64x2_t *)src);
        store_vec(&ring[2], *(const uint64x2_t *)(src + 2));
        memcpy(last_val.data(), src, sizeof(src));

        /* 7. rotating verified-ALU face on the LAST burst's last pair */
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
                report_fail_msg("%s: ROT-ALU miscompare round=%zu phase=%d "
                                "(reread bursts all matched golden — corruption on "
                                "the integer ALU face) got=0x%016lx%016lx "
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
}
#endif /* __aarch64__ */

static int ldp_reread_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int ldp_reread_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int ldp_reread2_run(struct test *test, int cpu)
{
#if !defined(__aarch64__)
    (void)test; (void)cpu;
    return EXIT_SKIP;
#else
    return ldp_flood_reread_run<2>(test, cpu);
#endif
}
static int ldp_reread3_run(struct test *test, int cpu)
{
#if !defined(__aarch64__)
    (void)test; (void)cpu;
    return EXIT_SKIP;
#else
    return ldp_flood_reread_run<3>(test, cpu);
#endif
}

DECLARE_TEST(ldp_neon_flood_reread2, "LDP dual-port flood MULTI-READ deferred-final arm N=2 (batch-1 directive A): the same 32-byte source burst-loaded twice — burst #1 shadowed (not compared), the FLOOD pair-load storm over SCRATCH interposed between the reads (never the source under verification — no forwarding confusion), then burst #2 verified as the ONLY gate; the fail message carries read#/word/got/末次 want/首读 so transient-vs-persistent is answered in one line (first clean + last wrong = a later load bitten in flight; both wrong = persistent), plus the CLEAN/DIRTY verdict (fresh source re-read vs golden copy — memory clean = in-flight, hit2 locate signature), dead-load validation, ring write-back read-back face, and the ROT-ALU verified face; house pins, random data; the original ldp_neon_flood remains the single-read control arm")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ldp_reread_init,
    .test_run = ldp_reread2_run,
    .test_cleanup = ldp_reread_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(ldp_neon_flood_reread3, "LDP dual-port flood MULTI-READ deferred-final arm N=3 (batch-1 directive A, depth tier): the same 32-byte source burst-loaded three times — burst #1 and #2 shadowed, the FLOOD pair-load storm over SCRATCH interposed between every consecutive read pair, burst #3 the only verified gate; fail message carries read#/word/got/末次 want/首读 (transient-vs-persistent in one line) + CLEAN/DIRTY verdict (fresh source re-read vs golden copy), dead-load validation, ring write-back read-back face, ROT-ALU verified face; house pins, random data; original ldp_neon_flood remains the single-read control arm")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ldp_reread_init,
    .test_run = ldp_reread3_run,
    .test_cleanup = ldp_reread_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(ldp_neon_flood, "LDP dual-port return flood with ring write-back (0203_test family variant V5b): sequence 3's five-registers-mid-broadcast shape (the 10-29 vprintk autopsy) in its NEON-era encoding — ONE instruction, TWO q registers, 256 bits through the load-return ports — flooded: a burst of FLOOD=16 house-pinned ldp %q0,%q1 pairs (32 q registers, 512 bits per burst) over a fresh random 32-byte source with no compare or branch inside, then a batched tail compare (ZERO/GARBAGE triage with read index); plus the bulletin-board's own write face: the source stored into a ring entry every round and read back a FULL ROUND later against a pure-C shadow (no store-to-load forwarding shelter at that distance) — the sequence-3 copy-to-board-and-verify shape; rotating verified-ALU face vs pure-scalar #373 golden, dead load at round top (value validated since batch-1: write-never scratch, birth poison golden), back-to-back double store, board read-back CLEAN/DIRTY verdict; house pins (single ldp q,q / ldr q / str q asm forms, compiler-allocated registers, zero literal register numbers), random data; honest boundary: the burst hits the same source, so beyond the first pair the flooded path is store-to-load forwarding as much as first fetch")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ldp_neon_flood_init,
    .test_run = ldp_neon_flood_run,
    .test_cleanup = ldp_neon_flood_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
