/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b rw_flood_chase
 * @parblock
 * Read-write both-directions flood around the dependent-chain chase
 * (0203_test family, variant V9 — 2026-12-04).
 *
 * The panic-reverse profile's firing condition is ALL-CORE
 * CONCURRENCY, and this machine's only 6/6-crashing load
 * (memcpy_l2_cache_size, lambda=0.018/s measured) was a mixed
 * read/write flood. The chase batteries so far are read-only
 * sentinels. This variant interposes a WRITE-side flood INSIDE the
 * outstanding-load window: K=8 leg-1 fetches are issued (in flight),
 * then — before any is consumed — 8 groups of back-to-back
 * QUADRUPLE same-value stores (the dstr4 family shape: one NEON
 * value stored to four destinations, a memcpy-broadcast x
 * store-density amplifier) hammer the store path while the loads
 * fly. The LSU's load-return path and store path are then both
 * saturated — the recipe shape closest to the historical 6/6 crash.
 *
 * Write-side detection face (inherited from the dstr4/strfwd family
 * semantics): each round writes a FRESH random value to every group
 * of four destinations and updates a pure-C shadow (last_val); the
 * NEXT round reads all four back (a full round of distance — the
 * write has long left the store buffer, so a lost/corrupted store
 * cannot hide behind store-to-load forwarding) and byte-compares
 * against the shadow. A read-back that matches a STALE (older)
 * shadow value reports STALE; zero reports ZERO; anything else
 * GARBAGE. The first round reads back the init-written values.
 *
 * Read-side detection machinery inherited verbatim from the
 * chase_neon_mlp chassis: stage-1 LSU face (byte-exact compare,
 * ZERO / WRONG-SLOT all-slots shadow location / GARBAGE triage with
 * ring attribution), stage-2 ROT-ALU face (read-back cargo x fresh
 * second source through vaddq/veorq/vandq/vorrq phase=round%4 vs
 * pure scalar C golden, issue #373 discipline), dead load at round
 * top (family 55-record signature), back-to-back double store
 * (temp+results).
 *
 * Per the user's 2026-12-04 directives: C++ load structure, house
 * pins only (single "ldr %q0, [%1]" / "ldr %0, [%1]" / "str %q0,
 * [%1]" asm volatile forms, "=w"/"=r" compiler-allocated registers,
 * zero literal register numbers), NEON cargo (uint64x2_t), fully
 * random data (random64 goldens).
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — that fault mode is a crash,
 * not a miscompare, exactly as it was for its victims.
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
static constexpr size_t   W_GROUPS = 8;          /* store-flood groups per round */
static constexpr size_t   W_DESTS  = 4;          /* quadruple store per group (dstr4 shape) */
static constexpr size_t   W_TOTAL  = W_GROUPS * W_DESTS;

#if defined(__aarch64__)
namespace {
/* rowmajor-family load/store pins: single-instruction forms pinned,
 * registers free */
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

static int rw_flood_chase_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int rw_flood_chase_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int rw_flood_chase_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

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
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    /* write-flood destinations: W_GROUPS x W_DESTS quadruple-store groups.
     * Init: 0x5A-poisoned (the family's lost-write detection face), one
     * round of initial values written + shadowed so round 0 has something
     * honest to read back. */
    std::vector<uint64_t> wdst(W_TOTAL * 2, 0x5A5A5A5A5A5A5A5AULL);
    std::vector<uint64_t> last_val(W_TOTAL * 2, 0);   /* pure-C write-side golden */
    for (size_t g = 0; g < W_GROUPS; ++g) {
        uint64_t v[2] = { random64(), random64() };
        for (size_t d = 0; d < W_DESTS; ++d) {
            const size_t idx = g * W_DESTS + d;
            store_vec(&wdst[idx * 2], *(uint64x2_t *)v);
            memcpy(&last_val[idx * 2], v, sizeof(v));
        }
    }

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 0. WRITE-SIDE READ-BACK: verify the PREVIOUS round's quadruple
         *    stores a full round later (a lost/corrupted store cannot hide
         *    behind store-to-load forwarding at this distance). */
        for (size_t idx = 0; idx < W_TOTAL; ++idx) {
            const uint64x2_t back = load_vec(&wdst[idx * 2]);
            uint64_t b[2];
            memcpy(b, &back, sizeof(b));
            if (b[0] != last_val[idx * 2] || b[1] != last_val[idx * 2 + 1]) {
                if (b[0] == 0 && b[1] == 0)
                    report_fail_msg("%s: write-face read-back miscompare round=%zu "
                                    "dest=%zu ZERO capture (store lost, read back zero)",
                                    test->id, round, idx);
                else
                    report_fail_msg("%s: write-face read-back miscompare round=%zu "
                                    "dest=%zu got=0x%016lx%016lx want=0x%016lx%016lx "
                                    "— GARBAGE (in-flight raw corruption on the "
                                    "pinned store or its read-back)",
                                    test->id, round, idx,
                                    (unsigned long)b[1], (unsigned long)b[0],
                                    (unsigned long)last_val[idx * 2 + 1],
                                    (unsigned long)last_val[idx * 2]);
                return EXIT_FAILURE;
            }
        }

        /* 1. draw K DISTINCT slots (rejection redraw — a birthday collision
         *    would let one ring's cargo write overwrite another ring's golden) */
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
        /* 2. fresh random cargo, fresh second source and the scalar golden
         *    per ring; goldens written to the drawn slots + shadow sync */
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

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. PHASE A — the MLP multiplication: K back-to-back leg-1 table
         *    loads, all issued, NONE consumed yet. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;   /* legs 1 + mask */

#ifdef INJ1    /* leg-1 corrupted: folded onto the adjacent legal slot */
        off[0] = ((want_idx[0] + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 5. WRITE FLOOD inside the outstanding-load window: W_GROUPS
         *    back-to-back QUADRUPLE same-value stores (dstr4 shape) hammer
         *    the store path while the K leg-1 fetches fly — the LSU runs
         *    both directions saturated. */
        for (size_t g = 0; g < W_GROUPS; ++g) {
            uint64_t v[2] = { random64(), random64() };
            const uint64x2_t vv = *(const uint64x2_t *)v;
#ifdef INJ5    /* write-side: one destination's store silently clobbered */
            if (g == 0) {
                uint64_t bad[2] = { v[0] ^ 0x1, v[1] };
                store_vec(&wdst[0], *(const uint64x2_t *)bad);   /* dest 0: value corrupted */
                store_vec(&wdst[1 * 2], vv);
                store_vec(&wdst[2 * 2], vv);
                store_vec(&wdst[3 * 2], vv);
                memcpy(&last_val[0], v, sizeof(v));
                memcpy(&last_val[2], v, sizeof(v));
                memcpy(&last_val[4], v, sizeof(v));
                memcpy(&last_val[6], v, sizeof(v));
                continue;
            }
#endif
            store_vec(&wdst[(g * W_DESTS + 0) * 2], vv);
            store_vec(&wdst[(g * W_DESTS + 1) * 2], vv);
            store_vec(&wdst[(g * W_DESTS + 2) * 2], vv);
            store_vec(&wdst[(g * W_DESTS + 3) * 2], vv);
            for (size_t d = 0; d < W_DESTS; ++d)
                memcpy(&last_val[(g * W_DESTS + d) * 2], v, sizeof(v));
        }

        /* 6. PHASE B — K leg-2 address computes + K back-to-back leg-3
         *    NEON cargo fetches; each fetch waits only on its OWN ring's
         *    leg-1 (the write flood sat between them). */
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

        /* 7. stage 1 — per-ring LSU face: byte-exact compare + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: ring=%zu rw-flood dependent-chain NEON "
                                    "cargo miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, k, round, (size_t)want_idx[k]);
                } else {
                    /* wrong-slot hunt: locate the read-back among all 64 slots'
                     * shadows — a folded garbage offset lands on a real slot */
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: ring=%zu rw-flood dependent-chain NEON "
                                        "cargo miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "— folded leg-1 offset (masked garbage) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: ring=%zu rw-flood dependent-chain NEON "
                                        "cargo miscompare round=%zu slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON load)",
                                        test->id, k, round, (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                }
                return EXIT_FAILURE;
            }
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        got[0] = veorq_u64(got[0], vdupq_n_u64(1));
#endif

        /* 8. stage 2 — per-ring rotating-ALU face: the ACTUAL read-back cargo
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
                                    test->id, k, round, (size_t)want_idx[k], phase,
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

/* ---- batch-1 directive 1.5: the same-address-pair write-flood variant ----
 * Each quadruple-store group becomes TWO same-address PAIRS: pair A (stores
 * #0/#1, dst[1]=dst[0]) carries value v, pair B (stores #2/#3, dst[3]=dst[2])
 * carries v^0xA5 — same value WITHIN a pair (the dstr4 same-value flood shape
 * preserved), distinct values BETWEEN pairs (the discriminator).  The
 * next-round read-back asks "did the LAST group win": B's slot reading v
 * (pair A's value) = the earlier pair's data won the last position —
 * reorder/mis-steer evidence (hypothesis a'). */
static int rw_flood_chase_waw_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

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

    /* write-flood destinations: per group TWO same-address pairs (slots
     * A=g*4+0 and B=g*4+2 — the +1/+3 store slots alias them).  Init
     * 0x5A-poisoned, one honest round written + shadowed. */
    std::vector<uint64_t> wdst(W_TOTAL * 2, 0x5A5A5A5A5A5A5A5AULL);
    std::vector<uint64_t> last_val(W_TOTAL * 2, 0);
    for (size_t g = 0; g < W_GROUPS; ++g) {
        uint64_t va[2] = { random64(), random64() };
        uint64_t vb[2] = { va[0] ^ 0xA5A5A5A5A5A5A5A5ULL, va[1] ^ 0xA5A5A5A5A5A5A5A5ULL };
        const size_t sa = (g * W_DESTS + 0) * 2;
        const size_t sb = (g * W_DESTS + 2) * 2;
        store_vec(&wdst[sa], *(const uint64x2_t *)va);
        store_vec(&wdst[sa], *(const uint64x2_t *)va);   /* dst[1]=dst[0] */
        store_vec(&wdst[sb], *(const uint64x2_t *)vb);
        store_vec(&wdst[sb], *(const uint64x2_t *)vb);   /* dst[3]=dst[2] */
        memcpy(&last_val[sa], va, sizeof(va));
        memcpy(&last_val[sb], vb, sizeof(vb));
    }

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);

        /* 0. WRITE-SIDE READ-BACK a full round later, with the
         * same-address-pair attribution: each pair's slot must return ITS
         * OWN value; the OTHER pair's value at a slot = the pair data
         * crossed (reorder/mis-steer); ZERO/GARBAGE inherited. */
        for (size_t g = 0; g < W_GROUPS; ++g) {
            const size_t sa = (g * W_DESTS + 0) * 2;
            const size_t sb = (g * W_DESTS + 2) * 2;
            for (int which = 0; which < 2; ++which) {
                const size_t s = which ? sb : sa;
                const size_t other = which ? sa : sb;
                const uint64x2_t back = load_vec(&wdst[s]);
                uint64_t b[2];
                memcpy(b, &back, sizeof(b));
                if (b[0] != last_val[s] || b[1] != last_val[s + 1]) {
                    const bool crossed = (b[0] == last_val[other]
                                          && b[1] == last_val[other + 1]);
                    if (b[0] == 0 && b[1] == 0)
                        report_fail_msg("%s: WAW write-face read-back round=%zu "
                                        "pair=%c ZERO capture (stores lost)",
                                        test->id, round, which ? 'B' : 'A');
                    else if (crossed)
                        report_fail_msg("%s: WAW write-face read-back round=%zu "
                                        "pair=%c got=0x%016lx%016lx — the OTHER "
                                        "pair's value (want=0x%016lx%016lx) won "
                                        "this slot: CROSS-PAIR store data "
                                        "crossed (reorder/mis-steer evidence)",
                                        test->id, round, which ? 'B' : 'A',
                                        (unsigned long)b[1], (unsigned long)b[0],
                                        (unsigned long)last_val[s + 1],
                                        (unsigned long)last_val[s]);
                    else
                        report_fail_msg("%s: WAW write-face read-back round=%zu "
                                        "pair=%c got=0x%016lx%016lx "
                                        "want=0x%016lx%016lx — GARBAGE "
                                        "(corrupted store or read-back)",
                                        test->id, round, which ? 'B' : 'A',
                                        (unsigned long)b[1], (unsigned long)b[0],
                                        (unsigned long)last_val[s + 1],
                                        (unsigned long)last_val[s]);
                    return EXIT_FAILURE;
                }
            }
        }

        /* 1..4: the chase machinery verbatim (distinct-slot draw, goldens,
         * dead load, K leg-1 issue). */
        uint64_t want_idx[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                const uint64_t d = random64() % SLOTS;
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_idx[j] == d);
                if (!dup) { want_idx[k] = d; break; }
                if (++redraws > MAX_REDRAW) {
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu",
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
        (void)load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;

        /* 5. WRITE FLOOD — the same-address-pair quadruple: pair A same
         *    value v twice to one slot, pair B same value v^0xA5 twice to
         *    another; between pairs the values differ (the discriminator). */
        for (size_t g = 0; g < W_GROUPS; ++g) {
            uint64_t va[2] = { random64(), random64() };
            uint64_t vb[2] = { va[0] ^ 0xA5A5A5A5A5A5A5A5ULL,
                               va[1] ^ 0xA5A5A5A5A5A5A5A5ULL };
            const size_t sa = (g * W_DESTS + 0) * 2;
            const size_t sb = (g * W_DESTS + 2) * 2;
            store_vec(&wdst[sa], *(const uint64x2_t *)va);
            store_vec(&wdst[sa], *(const uint64x2_t *)va);
#ifdef INJ6    /* pair B's slot receives pair A's value while the shadow keeps
                * vb — the CROSS arm (one-sided injection: shadow must NOT
                * follow the injected data, or it compares self-consistent) */
            if (g == 0) {
                store_vec(&wdst[sb], *(const uint64x2_t *)va);
                store_vec(&wdst[sb], *(const uint64x2_t *)va);
            } else
#endif
            {
                store_vec(&wdst[sb], *(const uint64x2_t *)vb);
                store_vec(&wdst[sb], *(const uint64x2_t *)vb);
            }
            memcpy(&last_val[sa], va, sizeof(va));
            memcpy(&last_val[sb], vb, sizeof(vb));
        }

        /* 6..8: PHASE B + stage-1 + stage-2 verbatim. */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(base + (off[k] + CARGO_OFF) / 8);
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0)
                    report_fail_msg("%s: ring=%zu waw-flood cargo miscompare "
                                    "round=%zu slot=%zu ZERO capture",
                                    test->id, k, round, (size_t)want_idx[k]);
                else
                    report_fail_msg("%s: ring=%zu waw-flood cargo miscompare "
                                    "round=%zu slot=%zu got=0x%016lx%016lx "
                                    "want=0x%016lx%016lx — GARBAGE",
                                    test->id, k, round, (size_t)want_idx[k],
                                    (unsigned long)back[1], (unsigned long)back[0],
                                    (unsigned long)golden[k][1],
                                    (unsigned long)golden[k][0]);
                return EXIT_FAILURE;
            }
        }
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: ring=%zu ROT-ALU miscompare round=%zu "
                                    "phase=%d got=0x%016lx want=0x%016lx",
                                    test->id, k, round, phase,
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

static int rw_waw_init(struct test *test) { (void)test; return EXIT_SUCCESS; }
static int rw_waw_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(rw_flood_chase_waw, "same-address-pair write flood around the dependent-chain chase (0203 batch-1 write-side arm): each quadruple-store group becomes TWO same-address pairs — pair A (dst[1]=dst[0]) stores value v twice to one slot, pair B (dst[3]=dst[2]) stores v^0xA5 twice to another (same value WITHIN a pair preserves the dstr4 same-value flood shape; distinct values BETWEEN pairs make ordering visible); the K=8 leg-1 fetches fly while the pairs hammer the store path; next-round read-back with pair attribution: a slot returning the OTHER pair's value = the pair data crossed (reorder/mis-steer evidence, the a' hypothesis face), ZERO = stores lost, GARBAGE = corruption; chase machinery (distinct-slot draw, stage-1 compare, stage-2 ROT-ALU) inherited; the original rw_flood_chase stays the pure-dstr4 control arm; house pins, random data, NEON cargo")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = rw_waw_init,
    .test_run = rw_flood_chase_waw_run,
    .test_cleanup = rw_waw_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(rw_flood_chase, "read-write both-directions flood around the dependent-chain chase (0203_test family variant V9): K=8 leg-1 fetches issued in flight, then — before any is consumed — 8 groups of back-to-back QUADRUPLE same-value stores (the dstr4 memcpy-broadcast x store-density shape) hammer the store path while the loads fly, the LSU running both directions saturated — the recipe shape closest to this machine's only 6/6-crashing load (memcpy_l2_cache_size, read/write mixed flood); write-side face: fresh random value per group per round, read back a FULL ROUND later (no store-to-load forwarding shelter) against a pure-C last_val shadow with ZERO/GARBAGE triage, 0x5A-poisoned init; read-side face inherited from the mlp chassis: stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU vs pure-scalar #373 golden + dead load at round top + back-to-back double store; house pins (single ldr q / ldr GPR / str q asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; known boundary inherited: post-mask composed-address corruption is a wild-address crash, as it was for its victims")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = rw_flood_chase_init,
    .test_run = rw_flood_chase_run,
    .test_cleanup = rw_flood_chase_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
