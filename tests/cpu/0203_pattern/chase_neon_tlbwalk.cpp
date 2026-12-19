/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_tlbwalk
 * @parblock
 * TLB-walk leg of the dependent chase (0203_test family, variant
 * V3 — 2026-12-04).
 *
 * The panic-reverse profile carries a translation-side submode: the
 * 10-30 vmcore's spurious translation fault, and the bit48 ghost
 * address that struck exactly in the address's high bits — the page
 * table walker's territory. No detector has ever covered it. This
 * battery forces every leg-3 fetch to walk: a 16 MB anonymous region
 * (madvise NOHUGEPAGE — no THP shelter, 4K pages only) holds 64
 * sparse cargo slots, one slot per 256 KB — every slot its own
 * distant 4K page. With all-core workers rotating over 64 slots the
 * per-core dTLB (48-entry class) never retains the working set:
 * every fetch misses, every fetch walks the page tables — the load
 * crosses BOTH the LSU's return path AND the PTW's translation
 * path, the two surfaces the profile's translation submode demands.
 *
 * Static random goldens: the region is filled with random data in
 * test_init (per-slot 128-bit cargo + a pure-C shadow twin); the
 * walk axis needs no per-round rewriting — the region stays
 * read-only shared by all workers of the forked child (one 16 MB
 * mapping per RUNNING test process, disclosed; the write traffic
 * that would thrash the walker is deliberately absent — this is the
 * translation-path battery, the write side is rw_flood_chase's).
 * K=8 rings per round draw distinct slots; leg-1 stays the near
 * table walk (the champion chain's first leg), leg-3 walks.
 *
 * Detection machinery inherited: stage-1 ZERO / WRONG-SLOT (shadow
 * localization) / GARBAGE triage with ring attribution, stage-2
 * ROT-ALU vs pure-scalar golden (#373 discipline), dead load at
 * round top, back-to-back double store. House pins only, C++
 * structure, random data, NEON cargo — the user's 2026-12-04
 * directives.
 *
 * Known boundary, inherited verbatim: a corruption striking the
 * composed address AFTER the mask escapes the bounding transform
 * and dereferences a wild address — a crash, not a miscompare,
 * exactly as it was for its victims (see addr_shadow_chase for the
 * instrumented face of that mode). Walk boundary, disclosed: the
 * region is 16 MB — large enough to defeat L1/L2 TLB retention under
 * the all-core rotation, but a host with unusually large TLBs could
 * retain more than expected; the NOHUGEPAGE madvise keeps the page
 * count honest (4096 x 4K pages).
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/mman.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr size_t   REGION_BYTES = 16u << 20;      /* 16 MB, 4096 x 4K pages */
static constexpr uint64_t PAGE_STRIDE  = REGION_BYTES / SLOTS;  /* 256 KB per slot */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * PAGE_STRIDE;  /* page-domain mask:
                                                                     * keeps every legal page-
                                                                     * aligned slot offset,
                                                                     * folds garbage onto one */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */
static constexpr size_t   MAX_REDRAW   = 100;   /* rejection-redraw budget */
static constexpr size_t   K = 8;                 /* MLP depth */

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

struct walk_state {
    void     *region;      /* the 16 MB NOHUGEPAGE mapping (read-only after init) */
    uint64_t *shadow;      /* pure-C twin of every slot's cargo */
};

static int chase_neon_tlbwalk_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SUCCESS;    /* run() reports the honest SKIP */
#else
    auto *st = new walk_state;
    st->region = mmap(nullptr, REGION_BYTES, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (st->region == MAP_FAILED) {
        report_fail_msg("%s: mmap of %zu bytes failed", test->id, REGION_BYTES);
        delete st;
        return EXIT_FAILURE;
    }
    madvise(st->region, REGION_BYTES, MADV_NOHUGEPAGE);

    /* fill every slot with random cargo (first touch faults each distant
     * page in) + build the pure-C shadow twin */
    st->shadow = new uint64_t[SLOTS * 2];
    auto *bytes = (uint8_t *)st->region;
    for (size_t i = 0; i < SLOTS; ++i) {
        const uint64_t g0 = random64(), g1 = random64();
        st->shadow[i * 2] = g0;
        st->shadow[i * 2 + 1] = g1;
        memcpy(bytes + i * PAGE_STRIDE + CARGO_OFF, &g0, 8);
        memcpy(bytes + i * PAGE_STRIDE + CARGO_OFF + 8, &g1, 8);
    }
    test->data = st;
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_tlbwalk_cleanup(struct test *test)
{
#if defined(__aarch64__)
    auto *st = static_cast<walk_state *>(test->data);
    if (st) {
        if (st->region != MAP_FAILED)
            munmap(st->region, REGION_BYTES);
        delete[] st->shadow;
        delete st;
        test->data = nullptr;
    }
#endif
    (void)test;
    return EXIT_SUCCESS;
}

static int chase_neon_tlbwalk_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

    const walk_state *st = static_cast<const walk_state *>(test->data);
    auto *bytes = (const uint8_t *)st->region;
    const uint64_t *shadow = st->shadow;

    /* near-field leg-1 table: entry i = slot i's PAGE offset */
    std::vector<uint64_t> tbl(SLOTS);
    for (size_t i = 0; i < SLOTS; ++i)
        tbl[i] = (uint64_t)(i * PAGE_STRIDE);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. draw K DISTINCT slots (rejection redraw) */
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
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu",
                                    test->id, k);
                    return EXIT_FAILURE;
                }
            }
        }
        /* 2. fresh second source + scalar golden per ring (the region's
         *    cargo is the STATIC random golden written at init) */
        uint64_t src2[K][2];
        uint64_t golden_op[K][2];
        for (size_t k = 0; k < K; ++k) {
            src2[k][0] = random64();
            src2[k][1] = random64();
            golden_op[k][0] = rot_op_scalar(shadow[want_idx[k] * 2], src2[k][0], phase);
            golden_op[k][1] = rot_op_scalar(shadow[want_idx[k] * 2 + 1], src2[k][1], phase);
        }

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. PHASE A — K back-to-back near leg-1 table loads, none consumed. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&tbl[want_idx[k]]) & OFFSET_MASK;   /* legs 1 + mask */

#ifdef INJ1    /* leg-1 corrupted: folded onto the adjacent legal slot */
        off[0] = ((want_idx[0] + 1) % SLOTS) * PAGE_STRIDE;
#endif

        /* 5. PHASE B — K leg-3 NEON cargo fetches into the DISTANT pages:
         *    every fetch crosses the LSU return path AND the PTW. */
        uint64x2_t got[K];
        for (size_t k = 0; k < K; ++k)
            got[k] = load_vec(bytes + off[k] + CARGO_OFF);   /* legs 2 + 3 */

#ifdef INJ2    /* leg-3 cargo zeroed */
        { uint64x2_t z = vdupq_n_u64(0); memcpy(&got[0], &z, sizeof(z)); }
#endif
#ifdef INJ3    /* leg-3 cargo replaced with garbage */
        { uint64_t g[2] = { 0xfeedfacecafebabeULL, 0xdeadbeefdeadbeefULL };
          memcpy(&got[0], g, sizeof(g)); }
#endif

        /* 6. stage 1 — per-ring LSU/PTW face: byte-exact compare + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != shadow[want_idx[k] * 2] ||
                back[1] != shadow[want_idx[k] * 2 + 1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: ring=%zu tlbwalk chase NEON cargo "
                                    "miscompare round=%zu slot=%zu ZERO capture",
                                    test->id, k, round, (size_t)want_idx[k]);
                } else {
                    /* wrong-slot hunt against the static shadow */
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: ring=%zu tlbwalk chase NEON cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "— folded leg-1 offset (masked garbage) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, k, round, hit_slot,
                                        (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)shadow[want_idx[k] * 2 + 1],
                                        (unsigned long)shadow[want_idx[k] * 2]);
                    else
                        report_fail_msg("%s: ring=%zu tlbwalk chase NEON cargo "
                                        "miscompare round=%zu slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON walk load)",
                                        test->id, k, round, (size_t)want_idx[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)shadow[want_idx[k] * 2 + 1],
                                        (unsigned long)shadow[want_idx[k] * 2]);
                }
                return EXIT_FAILURE;
            }
        }

#ifdef INJ4    /* stage-1 passed; single bit flipped on the ALU-face input */
        got[0] = veorq_u64(got[0], vdupq_n_u64(1));
#endif

        /* 7. stage 2 — rotating-ALU face; results double-stored. */
        for (size_t k = 0; k < K; ++k) {
            const uint64x2_t t = rot_op_vec(got[k], load_vec(src2[k]), phase);
            vst1q_u64(&temp[k * 2], t);
            vst1q_u64(&results[k * 2], t);
            uint64_t lanes[2];
            memcpy(lanes, &t, sizeof(lanes));
            for (size_t j = 0; j < 2; ++j) {
                if (lanes[j] != golden_op[k][j]) {
                    report_fail_msg("%s: ring=%zu ROT-ALU miscompare round=%zu "
                                    "slot=%zu phase=%d got=0x%016lx want=0x%016lx",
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

DECLARE_TEST(chase_neon_tlbwalk, "TLB-walk leg of the dependent chase (0203_test family variant V3): the profile's translation-side submode (the 10-30 spurious translation fault, the bit48 ghost address — the page-table walker's territory, never covered by any detector) — every leg-3 fetch forced to walk: a 16 MB NOHUGEPAGE anonymous region (4096 x 4K pages, no THP shelter) holds 64 sparse cargo slots one slot per 256 KB, every slot its own distant page; all-core workers rotating over 64 slots defeat the 48-entry-class dTLB so every fetch misses and walks — crossing BOTH the LSU return path AND the PTW translation path; static random goldens (region filled at init, pure-C shadow twin, read-only shared by all workers of the forked child — one 16 MB mapping per running test process, disclosed; the write-side thrash belongs to rw_flood_chase); K=8 rings with distinct-slot rejection redraw, near leg-1 table walk inherited from the champion chain; stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU vs pure-scalar #373 golden + dead load at round top + back-to-back double store; house pins (single ldr q / ldr GPR asm forms, compiler-allocated registers, zero literal register numbers), random data, NEON cargo; walk boundary disclosed: 16 MB defeats L1/L2 TLB retention under all-core rotation but an unusually large TLB host could retain more; post-mask composed-address corruption remains a wild-address crash (addr_shadow_chase holds that face)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_tlbwalk_init,
    .test_run = chase_neon_tlbwalk_run,
    .test_cleanup = chase_neon_tlbwalk_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
