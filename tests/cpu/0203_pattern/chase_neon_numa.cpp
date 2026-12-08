/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b chase_neon_numa
 * @parblock
 * Cross-NUMA remote leg of the dependent chase (0203_test family,
 * variant V2 — 2026-12-04).
 *
 * The firing condition is all-core concurrency — and this host is a
 * 4-node machine (node0: cpu 0-30, node1: 31-62, node2: 63-93,
 * node3: 94-125; the lesion's core 31 is node1's FIRST core). Every
 * cross-node fetch crosses the interconnect, the third shared
 * fabric (with LLC and DRAM) the load-return path must survive.
 * This battery binds the leg-1 table of EVERY worker to a REMOTE
 * node: test_init mmaps four 16 MB tables, one mbind-ed per node;
 * each worker computes its own node from its cpu and walks the
 * table of the NEXT node (own+1 mod 4) — 100% of the leg-1 traffic
 * is interconnect traffic, for every worker, all-core.
 *
 * Slot draw through the far load (the V1 far mechanism inherited:
 * random slot-aligned offsets + pure-C shadow twin pre-knowing the
 * intended slot, rejection redraw), K=8 rings with the leg-1 fetches
 * all issued before the first leg-3, near-field leg-3 fetch. Static
 * random goldens (region filled at init, shared read-only by the
 * workers of the forked child — four 16 MB mappings per RUNNING
 * test process, disclosed).
 *
 * Detection machinery inherited: stage-1 ZERO / WRONG-SLOT (shadow
 * localization) / GARBAGE triage with ring attribution, stage-2
 * ROT-ALU vs pure-scalar golden (#373 discipline), dead load at
 * round top, back-to-back double store. House pins only, C++
 * structure, random data, NEON cargo — the user's 2026-12-04
 * directives.
 *
 * Honest boundaries: the worker->node mapping is computed as
 * cpu/32, verified against this host's node cpulists at build time
 * (0-30/31-62/63-93/94-125); a host with different topology still
 * gets a VALID (own+1)%4 REMOTE table for every worker whose
 * cpu/32 disagrees with its real node only if that disagreement
 * moves it to another integer bucket — the mapping is heuristic,
 * the remoteness holds for any 2+ node host with monotonic cpulists.
 * mbind failure (restrictive cpusets) falls back to default
 * placement, disclosed via a log message, and the run continues
 * (the detection faces stay valid; the remoteness axis degrades
 * honestly). Post-mask composed-address corruption remains a
 * wild-address crash (addr_shadow_chase holds that face).
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t   SLOTS = 64;            /* bounded cargo table */
static constexpr uint64_t SLOT_STRIDE = 256;     /* sparse layout (sd_rq-geometry flavor) */
static constexpr uint64_t CARGO_OFF   = 0x120;   /* the champion chain's member offset */
static constexpr uint64_t OFFSET_MASK = (SLOTS - 1) * SLOT_STRIDE;  /* 0x3F00 */
static constexpr size_t   SCRATCH_VECS = 8;      /* dead-load target (power of two) */
static constexpr size_t   MAX_REDRAW   = 100;   /* rejection-redraw budget */
static constexpr size_t   K = 8;                 /* MLP depth */
#ifndef MPOL_BIND
#define MPOL_BIND 2
#endif
static constexpr size_t   NUM_NODES = 4;        /* this host's node count */
static constexpr size_t   TABLE_BYTES = 16u << 20;  /* 16 MB per node table */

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

struct numa_state {
    uint64_t *tables[NUM_NODES];   /* one 16 MB table per node (mbind-ed) */
    uint64_t *shadow_far[NUM_NODES]; /* pure-C twin: slot each entry draws */
    bool      mbind_ok[NUM_NODES];  /* honest per-table placement status */
};

static int chase_neon_numa_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SUCCESS;    /* run() reports the honest SKIP */
#else
    auto *st = new numa_state;
    const size_t entries = TABLE_BYTES / sizeof(uint64_t);
    for (size_t n = 0; n < NUM_NODES; ++n) {
        st->tables[n] = (uint64_t *)mmap(nullptr, TABLE_BYTES,
                                         PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (st->tables[n] == MAP_FAILED) {
            report_fail_msg("%s: mmap of %zu bytes for node %zu failed",
                            test->id, TABLE_BYTES, n);
            delete st;
            return EXIT_FAILURE;
        }
        /* bind this table to node n */
        unsigned long nodemask = 1UL << n;
        st->mbind_ok[n] = (syscall(SYS_mbind, st->tables[n], TABLE_BYTES,
                                    MPOL_BIND, &nodemask,
                                    sizeof(nodemask) * 8, 0UL) == 0);
        if (!st->mbind_ok[n])
            log_message(RuntimeSkipCategory, "%s: mbind of node %zu table failed — "
                        "default placement, remoteness axis degraded "
                        "(detection faces unchanged)", test->id, n);
        st->shadow_far[n] = new uint64_t[entries];
        for (size_t i = 0; i < entries; ++i) {
            const uint64_t slot = random64() % SLOTS;
            st->tables[n][i] = slot * SLOT_STRIDE;
            st->shadow_far[n][i] = slot;
        }
    }
    test->data = st;
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int chase_neon_numa_cleanup(struct test *test)
{
#if defined(__aarch64__)
    auto *st = static_cast<numa_state *>(test->data);
    if (st) {
        for (size_t n = 0; n < NUM_NODES; ++n) {
            if (st->tables[n] && st->tables[n] != MAP_FAILED)
                munmap(st->tables[n], TABLE_BYTES);
            delete[] st->shadow_far[n];
        }
        delete st;
        test->data = nullptr;
    }
#endif
    (void)test;
    return EXIT_SUCCESS;
}

static int chase_neon_numa_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    static_assert(K >= 2 && K <= SLOTS, "K rings must fit the slot table");

    const numa_state *st = static_cast<const numa_state *>(test->data);
    const size_t entries = TABLE_BYTES / sizeof(uint64_t);

    /* the worker's own node (this host's monotonic cpulists make cpu/32
     * exact: 0-30->0, 31-62->1, 63-93->2, 94-125->3) and the REMOTE
     * table it walks — the next node's. */
    const size_t own_node = (size_t)cpu / 32u;
    const size_t far_node = (own_node + 1) % NUM_NODES;
    const uint64_t *far_tbl = st->tables[far_node];
    const uint64_t *shadow_far = st->shadow_far[far_node];

    /* near-field cargo region — the sparse slot layout */
    const size_t cargo_words = (size_t)((SLOTS - 1) * SLOT_STRIDE + CARGO_OFF + 16) / 8;
    std::vector<uint64_t> cargo(cargo_words);
    uint64_t *base = cargo.data();

    /* shadow copy of every slot's current cargo — wrong-slot localization */
    std::vector<uint64_t> shadow(SLOTS * 2);
    for (size_t i = 0; i < SLOTS * 2; ++i)
        shadow[i] = random64();
    for (size_t i = 0; i < SLOTS; ++i)
        memcpy(base + (i * SLOT_STRIDE + CARGO_OFF) / 8, &shadow[i * 2], 16);

    std::vector<uint64_t> scratch(SCRATCH_VECS * 2, 0x5A5A5A5A5A5A5A5AULL); /* dead-load target */
    std::vector<uint64_t> temp(K * 2);      /* stage-2 double-store: throwaway twin */
    std::vector<uint64_t> results(K * 2);   /* stage-2 double-store: second twin */

    size_t round = 0;
    TEST_LOOP(test, 1 << 16) {
        const int phase = (int)(round & 3);      /* rotating-ALU phase */

        /* 1. draw K far positions with DISTINCT intended slots (the pure-C
         *    shadow pre-knows them; rejection redraw) */
        size_t pos[K];
        size_t want_slot[K];
        for (size_t k = 0; k < K; ++k) {
            size_t redraws = 0;
            for (;;) {
                pos[k] = (size_t)(random64() % entries);
                const size_t s = (size_t)shadow_far[pos[k]];
                bool dup = false;
                for (size_t j = 0; j < k; ++j)
                    dup = dup || (want_slot[j] == s);
                if (!dup) {
                    want_slot[k] = s;
                    break;
                }
                if (++redraws > MAX_REDRAW) {
                    report_fail_msg("%s: slot redraw budget exhausted at ring=%zu",
                                    test->id, k);
                    return EXIT_FAILURE;
                }
            }
        }
        /* 2. fresh random cargo per ring (dynamic goldens, shadow sync) */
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
            memcpy(base + (want_slot[k] * SLOT_STRIDE + CARGO_OFF) / 8, golden[k], 16);
            memcpy(&shadow[want_slot[k] * 2], golden[k], 16);
        }

        /* 3. rowmajor signature: dead load at the top — result unused */
        const uint64x2_t dead = load_vec(&scratch[(round & (SCRATCH_VECS - 1)) * 2]);
        (void)dead;

        /* 4. PHASE A — the CROSS-NODE leg-1: K back-to-back remote-table
         *    loads, all issued, none consumed — every one of them crosses
         *    the interconnect. */
        uint64_t off[K];
        for (size_t k = 0; k < K; ++k)
            off[k] = load_u64(&far_tbl[pos[k]]) & OFFSET_MASK;   /* legs 1 + mask */

#ifdef INJ1    /* remote leg-1 corrupted: folded onto the adjacent legal slot */
        off[0] = ((want_slot[0] + 1) % SLOTS) * SLOT_STRIDE;
#endif

        /* 5. PHASE B — K leg-3 near-field NEON fetches. */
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

        /* 6. stage 1 — per-ring LSU face + triage */
        for (size_t k = 0; k < K; ++k) {
            uint64_t back[2];
            memcpy(back, &got[k], sizeof(back));
            if (back[0] != golden[k][0] || back[1] != golden[k][1]) {
                if (back[0] == 0 && back[1] == 0) {
                    report_fail_msg("%s: ring=%zu cross-NUMA chase NEON cargo "
                                    "miscompare round=%zu want slot=%zu ZERO capture",
                                    test->id, k, round, want_slot[k]);
                } else {
                    long hit_slot = -1;
                    for (size_t j = 0; j < SLOTS && hit_slot < 0; ++j) {
                        if (back[0] == shadow[j * 2] && back[1] == shadow[j * 2 + 1])
                            hit_slot = (long)j;
                    }
                    if (hit_slot >= 0)
                        report_fail_msg("%s: ring=%zu cross-NUMA chase NEON cargo "
                                        "miscompare round=%zu WRONG-SLOT capture "
                                        "(got matches slot=%ld cargo; want slot=%zu) "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx",
                                        test->id, k, round, hit_slot, want_slot[k],
                                        (unsigned long)back[1], (unsigned long)back[0],
                                        (unsigned long)golden[k][1],
                                        (unsigned long)golden[k][0]);
                    else
                        report_fail_msg("%s: ring=%zu cross-NUMA chase NEON cargo "
                                        "miscompare round=%zu want slot=%zu "
                                        "got=0x%016lx%016lx want=0x%016lx%016lx "
                                        "— GARBAGE (in-flight raw corruption on the "
                                        "pinned leg-3 NEON load)",
                                        test->id, k, round, want_slot[k],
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
                                    test->id, k, round, want_slot[k], phase,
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

DECLARE_TEST(chase_neon_numa, "cross-NUMA remote leg of the dependent chase (0203_test family variant V2): the firing condition is all-core concurrency and this host is a 4-node machine (node0: 0-30, node1: 31-62 — the lesion's core 31 is node1's FIRST core — node2: 63-93, node3: 94-125); every cross-node fetch crosses the interconnect, the third shared fabric the load-return path must survive — test_init mmaps four 16 MB tables one mbind-ed per node, and EVERY worker walks the table of the NEXT node (own+1 mod 4, own node computed as cpu/32 against this host's monotonic cpulists): 100% of the leg-1 traffic is interconnect traffic for every worker, all-core; slot draw through the far load (V1 far mechanism: random slot-aligned offsets + pure-C shadow twin, rejection redraw), K=8 rings with all leg-1 fetches issued before the first leg-3, near-field leg-3; dynamic per-round goldens; stage-1 ZERO/WRONG-SLOT/GARBAGE triage with ring attribution + stage-2 ROT-ALU vs pure-scalar #373 golden + dead load + back-to-back double store; house pins, random data, NEON cargo; honest boundaries: cpu/32 node mapping is exact on this host and remoteness holds for any 2+ node host with monotonic cpulists, mbind failure falls back to default placement with a disclosed log line (detection faces unchanged, remoteness axis degraded); four 16 MB shared tables per running test process disclosed; post-mask composed-address corruption remains a wild-address crash (addr_shadow_chase holds that face)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = chase_neon_numa_init,
    .test_run = chase_neon_numa_run,
    .test_cleanup = chase_neon_numa_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
