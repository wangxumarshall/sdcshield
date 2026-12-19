/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b l1d_b2_inval_refill
 * @test @b l1d_b2_pair_base
 * @parblock
 * B2 cross-core invalidation->refill axis (0103_pattern family,
 * excitation-pressure wave 3, 2026-12-16).
 *
 * Lineage: locv_b2_mrn_pair_interleave (tests/cpu/arm64/ — the 0102
 * fastest exciter on record, 113 ms to first fail with cpu-mask pinned
 * to core 179 under a full-socket load; docs/runs and the 09-23
 * registry). This battery transplants that geometry onto 0103's open
 * question: CPU27's three deferred L1 cache errors were ALL caught by
 * the RAS network at the dirty-writeback boundary — the face it never
 * sees is a bad value surviving the invalidation->refill->consumer
 * path. In B2's interleaved layout every recipe store false-shares a
 * cache line with the partner core, so the read-back rides
 * invalidation + refill at full cadence — exactly that delivery path.
 *
 * Two arms in one file (the discrimination geometry, as in locv B):
 *   l1d_b2_inval_refill — the pair shares ONE buffer with qwords
 *     interleaved (even qword = partner A, odd = partner B): every
 *     store false-shares its line, the partner's next access is an
 *     invalidation-induced L1D refill, and the verifying load-back
 *     rides the refill path the RAS network never covers.
 *   l1d_b2_pair_base — private per-thread buffer, identical recipe:
 *     partnership scaffolding, ZERO cross-core traffic. Baseline arm;
 *     B2 > base on 0103 would implicate the invalidation/refill path
 *     (the pre-registered locv-B readout, transplanted).
 *
 * Divergences from locv_b (all deliberate, disclosed):
 *   - the recipe's RMW is the 0103_pattern fold discipline — a
 *     house-pinned str/ldr pair (str %1,[%0] / ldr %0,[%1], the exact
 *     locv_b forms) on a per-round FRESH random qword computed by the
 *     k%4 rotating + - ^ & operator set (non-associative mix so no
 *     compiler can fold the repetition);
 *   - golden is per-round, write-time, per-thread private (srcA/srcB
 *     refilled from this thread's random64() every round — the
 *     injection one-sidedness rule: the golden never shares a line
 *     with anything another core can write);
 *   - no cross-thread atomics: the interleave arm NEVER dereferences
 *     the partner's slots (each thread reads back only its own
 *     qwords), so there is no liveness handshake to get wrong and no
 *     shared-writable state beyond the pair buffer itself.
 *
 * Detection: element-exact load-back compare vs the write-time golden,
 * ZERO round guard, message carries mode/element/round/got/want in one
 * packed report_fail_msg (the cleanup-abort lesson — one message, all
 * fields). INJ1/INJ2 compile-time detector self-test arms (never
 * defined in meson): INJ1 corrupts one load-back value in flight;
 * INJ2 boards a wrong qword before the store.
 *
 * KNOWN BOUNDARY (honest): B2's interference density is
 * every-element false sharing — orders above any natural producer's
 * rate; the arm is an exciter, not a rate model. The interleave
 * geometry pairs (cpu, cpu^1) — same cluster on this class of host;
 * on a topology where neighbors do not share an LLC domain the
 * invalidation pressure degrades gracefully (the arm still runs, the
 * readout weakens). Solo tail worker (odd thread count) writes its
 * own slots with no partner — harmless, the pair buffer sizing
 * reserves the slot.
 * @endparblock
 */

#include "sandstone.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static constexpr size_t B2_COUNT = 1024;   /* qwords per thread per round */

enum B2Mode { B2_BASE = 0, B2_INTERLEAVE = 1 };

struct B2Data {
    uint64_t *pairbuf;   /* pairs * 2 * B2_COUNT qwords, 64B-aligned */
};

#if defined(__aarch64__)

/* house pins — the exact locv_b forms (tests/cpu/arm64/
 * locv_b_pair_remote_store.cpp): single-instruction asm volatile,
 * compiler-allocated registers, zero literal register numbers. */
static inline void b2_store_qword(void *addr, uint64_t val) {
    __asm__ volatile ("str %1, [%0]" : : "r"(addr), "r"(val) : "memory");
}

static inline uint64_t b2_load_qword(const void *addr) {
    uint64_t res;
    __asm__ volatile ("ldr %0, [%1]" : "=r"(res) : "r"(addr) : "memory");
    return res;
}

/* k%4 rotating non-associative operator mix (+ - ^ &) — same set the
 * 0102 trigger recipe used; no self-inverse pair so CSE cannot fold
 * the round away. */
static inline uint64_t b2_mix(uint64_t a, uint64_t b, size_t k) {
    switch (k & 3) {
        case 0:  return a + b;
        case 1:  return a - b;
        case 2:  return a ^ b;
        default: return a & b;
    }
}
#endif /* __aarch64__ */

static int l1d_b2_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    /* pair buffer sized by the ACTUAL thread count (the locv_b
     * hard-coded-192 lesson): pairs = (n+1)/2, odd tail reserved. */
    const int pairs = (thread_count() + 1) / 2;
    auto *data = static_cast<B2Data *>(malloc(sizeof(B2Data)));
    data->pairbuf = static_cast<uint64_t *>(
        aligned_alloc(64, (size_t)pairs * 2 * B2_COUNT * sizeof(uint64_t)));
    if (!data->pairbuf) {
        free(data);
        return EXIT_FAILURE;
    }
    test->data = data;
    return EXIT_SUCCESS;
#endif
}

static int l1d_b2_run_common(struct test *test, int cpu, B2Mode mode)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    (void)mode;
    return EXIT_SKIP;
#else
    auto *data = static_cast<B2Data *>(test->data);
    const int pair = cpu >> 1;
    const int odd = cpu & 1;
    uint64_t *qbase = data->pairbuf + (size_t)pair * 2 * B2_COUNT;

    /* private per-thread recipe buffers (write-time golden inputs) */
    std::vector<uint64_t> srcA(B2_COUNT), srcB(B2_COUNT), expv(B2_COUNT);
    /* private RMW target for the baseline arm */
    std::vector<uint64_t> temp(B2_COUNT);

    size_t round = 0;
    TEST_LOOP(test, 1 << 12) {   /* heavy rounds: batch granularity ~4s */
        /* 1. fresh random recipe + write-time golden, per thread.
         *    The golden inputs NEVER share a line with the pair buffer
         *    (injection one-sidedness). */
        for (size_t k = 0; k < B2_COUNT; ++k) {
            srcA[k] = random64();
            srcB[k] = random64();
            expv[k] = b2_mix(srcA[k], srcB[k], k);
        }

        /* 2. the RMW storm. Interleave: own qwords only (2k+odd),
         *    every store false-shares the 64B line with the partner.
         *    Base: fully private line per element. */
        for (size_t k = 0; k < B2_COUNT; ++k) {
            const uint64_t val = b2_mix(srcA[k], srcB[k], k);
            uint64_t *slot =
                (mode == B2_INTERLEAVE) ? &qbase[2 * k + odd] : &temp[k];
#ifdef INJ2   /* wrong qword boarded before the store */
            if (k == 0)
                b2_store_qword(slot, val + 1);
            else
#endif
                b2_store_qword(slot, val);
            uint64_t r = b2_load_qword(slot);
#ifdef INJ1   /* one load-back value corrupted in flight */
            if (k == 0)
                r ^= 0x0000000100000001ULL;
#endif
            if (r != expv[k]) {
                report_fail_msg("%s: qword %zu miscompare mode=%s "
                                "round=%zu got=0x%016llx want=0x%016llx — "
                                "GARBAGE (bad value rode the store/verify "
                                "pair; interleave = invalidation/refill "
                                "delivery path, base = private-line path)",
                                test->id, k,
                                mode == B2_INTERLEAVE ? "B2-interleave"
                                                      : "B2-base",
                                round,
                                (unsigned long long)r,
                                (unsigned long long)expv[k]);
                return EXIT_FAILURE;
            }
        }
        ++round;
    }

    if (round == 0) {
        report_fail_msg("%s: TEST_LOOP never executed a round — "
                        "silent no-op, refusing to pass", test->id);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int l1d_b2_inval_run(struct test *test, int cpu) {
    return l1d_b2_run_common(test, cpu, B2_INTERLEAVE);
}

static int l1d_b2_base_run(struct test *test, int cpu) {
    return l1d_b2_run_common(test, cpu, B2_BASE);
}

static int l1d_b2_cleanup(struct test *test)
{
#if defined(__aarch64__)
    auto *data = static_cast<B2Data *>(test->data);
    if (data) {
        free(data->pairbuf);
        free(data);
        test->data = nullptr;
    }
#else
    (void)test;
#endif
    return EXIT_SUCCESS;
}

DECLARE_TEST(l1d_b2_inval_refill, "B2 cross-core invalidation->refill axis, interleave arm (0103_pattern excitation wave 3, 2026-12-16): lineage = locv_b2_mrn_pair_interleave — the 0102 fastest exciter on record (113 ms to first fail, cpu-mask pinned to core 179) — transplanted onto 0103's open question: all three CPU27 deferred L1 cache errors were caught at the dirty-writeback boundary, so the face the RAS network never sees is a bad value surviving invalidation->refill->consumer; the pair shares ONE interleaved buffer (even qword partner A, odd partner B) so every recipe store false-shares its line and the house-pinned str/ldr load-back rides invalidation + refill at full cadence; per-round fresh random recipe qwords mixed by the k%4 rotating + - ^ & set (non-associative, CSE-proof), write-time golden is per-thread private (never shares a line with anything the partner can write — injection one-sidedness); ZERO round guard, INJ1/INJ2 compile-time self-test arms never defined in meson; KNOWN BOUNDARY: every-element false sharing is an exciter, not a rate model, and the (cpu,cpu^1) pairing weakens gracefully on non-cluster neighbors")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_b2_init,
    .test_run = l1d_b2_inval_run,
    .test_cleanup = l1d_b2_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(l1d_b2_pair_base, "B2 cross-core invalidation->refill axis, baseline arm (0103_pattern excitation wave 3, 2026-12-16): the identical recipe with a fully PRIVATE per-thread RMW target — partnership scaffolding, zero cross-core traffic; the pre-registered discrimination readout (transplanted from the locv-B campaign): interleave > base on the target board implicates the invalidation/refill delivery path, base-level rates on both arms keep the pair buffer cost honest; same house pins, same per-round write-time golden, same INJ self-test arms")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_b2_init,
    .test_run = l1d_b2_base_run,
    .test_cleanup = l1d_b2_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
