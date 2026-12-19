/**
 * @copyright
 * Copyright 2026 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0.
 *
 * @test @b l1d_set_thrash_assoc
 * @parblock
 * L1D set-saturation / anti-LRU / burst-drain battery (0103_pattern
 * family, excitation-pressure wave 3, 2026-12-16).
 *
 * The user's 2026-12-16 question — "did you pressure the L1 cache
 * ITSELF?" — exposed the wave-1/2 shape: every battery so far drives
 * the L1D's INTERFACES (fill-in / writeback-out / load-hit / snoop).
 * This battery is the first to press the cache's INTERNAL body:
 *
 *   (1) SET SATURATION — ways+1 lines mapping to the SAME set are
 *       cycled: every access to the (W+1)-th line evicts a victim —
 *       100% conflict misses, the replacement logic picking a victim
 *       on every single access. If CPU27's fault is set-biased (the
 *       triple-event candidate signature IS a set index — PA[11:6]=1),
 *       concentrated same-set pressure is the rifle the window sweep
 *       (l1d_fill_sig_sweep) is not: it walks all sets uniformly while
 *       this battery can hold one set at maximum pressure for the
 *       whole round via the rotation below.
 *   (2) ANTI-LRU ORDERING — the set sweep visits lines forward on
 *       even reps and BACKWARD on odd reps, with the starting set
 *       rotating by rep — the access sequence the steady streaming
 *       batteries never produce (insert-then-evict-the-young-line;
 *       replacement-policy corner states a stable LRU stream never
 *       enters).
 *   (3) BURST DRAIN — every line of the window is BORN dirty (direct
 *       vst1q fill) and the (W+1)-th access of each set evicts a DIRTY
 *       victim: the writeback of the manifestation shape arrives in
 *       set-concentrated bursts, not the steady drain of
 *       l1d_dirty_evict_storm.
 *
 * Geometry is SELF-PROBED from sysfs cacheinfo (level 1, type Data):
 * coherency_line_size / number_of_sets / ways_of_associativity. Two
 * self-checks gate the probe: (a) sets*ways*line == size bytes; (b)
 * (sets*line) % 4096 == 0 — the saturation stride is a whole number
 * of 4 KiB pages, so VA[11:6] == PA[11:6] (VIPT) and the same-set
 * pinning is REAL, not aliased away by page coloring. On any host
 * where either check fails the battery skips honestly with reason
 * "to be implemented (geometry unsupported on this host)".
 *
 * Address map: line j of set s sits at base + s*LINE + j*STRIDE,
 * STRIDE = sets*line bytes. The window is SETS*LINE*(WAYS+1) bytes
 * ((W+1) lines per set, one window, private per worker) + a golden
 * mirror of identical geometry. Per round: both refilled with fresh
 * random q-words (born dirty) -> set sweep with rep-parity direction
 * and rotating set start (anti-LRU) -> mirror folded with the
 * IDENTICAL operator sequence and visit order -> full-window
 * element-exact compare (the verify reads of early sets are
 * refills: the delivery-path face stays in play).
 *
 * Fold operator inherited verbatim from l1d_fill_sig_sweep /
 * l1d_dirty_evict_storm (XOR/ADD interleave, non-associative,
 * CSE-proof). ZERO round guard; INJ1/INJ2 compile-time detector
 * self-test arms (never defined in meson).
 *
 * KNOWN BOUNDARY (honest): sysfs cacheinfo is the firmware's story —
 * a host reporting wrong geometry degrades the same-set pinning
 * (checks (a)/(b) catch arithmetic lies, not microarchitectural
 * ones); fold fixed-point coincidence ~2^-64/word. The set-pinning
 * guarantee depends on the cache's indexing scheme: for VIPT the
 * stride arithmetic pins sets unconditionally; for PIPT the
 * beyond-bit-[11:6] set bits (a 256-set L1D needs PA[13:12] too)
 * depend on physical page coloring that this battery neither
 * controls nor checks — best-effort under page fragmentation
 * (fresh large allocations make same-colored pages likely, never
 * guaranteed). Huge pages would need PA-aware coloring this battery
 * does not do. The probe reads cpu0's geometry only (homogeneous
 * fleet assumption — big.LITTLE hosts would need per-worker probes).
 * A runtime address-map invariant guard (8*qw == s*line + j*stride)
 * refuses to run a fictional geometry if this file's unit math ever
 * regresses (the first draft's 16B-unit/8B-element trap).
 * @endparblock
 */

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cassert>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__aarch64__)
namespace {
constexpr uint64x2_t EMASK = {0x5A5A5A5A5A5A5A5AULL, 0x5A5A5A5A5A5A5A5AULL};
constexpr uint64x2_t AMASK = {0x0101010101010101ULL, 0x0101010101010101ULL};

static inline uint64x2_t fold1(uint64x2_t v) {
    return vaddq_u64(veorq_u64(v, EMASK), AMASK);
}

static inline uint64_t *align64(std::vector<uint64_t> &v) {
    uintptr_t p = (uintptr_t)v.data();
    p = (p + 63) & ~(uintptr_t)63;
    return (uint64_t *)p;
}

/* sysfs L1D geometry probe. Returns 0 on success and fills the
 * out-params; returns -1 when the index is missing, and -2/-3 when
 * a self-check fails (the caller maps these to honest skips). */
static int probe_l1d_geometry(size_t *line, size_t *sets, size_t *ways)
{
    char path[256];
    for (int idx = 0; idx < 16; ++idx) {
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/level", idx);
        FILE *f = fopen(path, "r");
        if (!f) break;              /* no more indices */
        int level = 0;
        if (fscanf(f, "%d", &level) != 1) level = -1;
        fclose(f);
        if (level != 1) continue;
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/type", idx);
        f = fopen(path, "r");
        if (!f) continue;
        char type[32] = {0};
        if (fscanf(f, "%31s", type) != 1) type[0] = 0;
        fclose(f);
        if (strcmp(type, "Data") != 0) continue;

        long l_line = 0, l_sets = 0, l_ways = 0, l_size = 0;
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/coherency_line_size", idx);
        f = fopen(path, "r"); if (!f) return -1;
        if (fscanf(f, "%ld", &l_line) != 1) { fclose(f); return -1; }
        fclose(f);
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/number_of_sets", idx);
        f = fopen(path, "r"); if (!f) return -1;
        if (fscanf(f, "%ld", &l_sets) != 1) { fclose(f); return -1; }
        fclose(f);
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/ways_of_associativity", idx);
        f = fopen(path, "r"); if (!f) return -1;
        if (fscanf(f, "%ld", &l_ways) != 1) { fclose(f); return -1; }
        fclose(f);
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/size", idx);
        f = fopen(path, "r"); if (!f) return -1;
        if (fscanf(f, "%ld", &l_size) != 1) { fclose(f); return -1; }
        fclose(f);

        *line = (size_t)l_line; *sets = (size_t)l_sets; *ways = (size_t)l_ways;
        /* self-check (a): sets*ways*line == size (KiB unit in sysfs) */
        if ((size_t)l_size * 1024 != *line * *sets * *ways) return -2;
        /* self-check (b): stride (sets*line) multiple of 4096 — VIPT
         * same-set pinning is real for 4 KiB pages */
        if ((*sets * *line) % 4096 != 0) return -3;
        return 0;
    }
    return -1;
}
} // namespace
#endif /* __aarch64__ */

static int l1d_set_thrash_assoc_init(struct test *test)
{
    (void)test;
#if !defined(__aarch64__)
    return EXIT_SKIP;
#else
    size_t line, sets, ways;
    const int rc = probe_l1d_geometry(&line, &sets, &ways);
    if (rc == -1) {
        log_skip(CpuNotSupportedSkipCategory, "%s: to be implemented (placeholder): sysfs L1D "
                 "cacheinfo unavailable on this host — geometry "
                 "self-probe failed, refusing to guess", test->id);
        return EXIT_SKIP;
    }
    if (rc == -2) {
        log_skip(CpuNotSupportedSkipCategory, "%s: to be implemented (placeholder): sysfs L1D "
                 "geometry self-check (a) failed — sets*ways*line != "
                 "size; set-saturation stride would be fictional",
                 test->id);
        return EXIT_SKIP;
    }
    if (rc == -3) {
        log_skip(CpuNotSupportedSkipCategory, "%s: to be implemented (placeholder): sysfs L1D "
                 "geometry self-check (b) failed — stride not a 4 KiB "
                 "multiple, VIPT same-set pinning unverifiable on this "
                 "host", test->id);
        return EXIT_SKIP;
    }
    return EXIT_SUCCESS;
#endif
}

static int l1d_set_thrash_assoc_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    size_t line, sets, ways;
    if (probe_l1d_geometry(&line, &sets, &ways) != 0) {
        log_skip(CpuNotSupportedSkipCategory, "%s: geometry vanished between init and run",
                 test->id);
        return EXIT_SKIP;
    }
    const size_t stride = sets * line;              /* bytes per way-step */
    const size_t nlines_per_set = ways + 1;
    const size_t window_bytes = stride * nlines_per_set;
    const size_t total_q = window_bytes / 16;        /* 128-bit q-words */

    /* per-worker private window + golden mirror (64B-aligned) */
    std::vector<uint64_t> wstore(total_q * 2 + 8);
    std::vector<uint64_t> gstore(total_q * 2 + 8);
    uint64_t *w = align64(wstore);
    uint64_t *g = align64(gstore);

    const size_t lines_per_page = 4096 / line;      /* lines in one page */

    size_t round = 0;
    TEST_LOOP(test, 1 << 12) {   /* heavy rounds: batch granularity ~4s */
        /* 1. fill BOTH buffers with fresh random q-words — born dirty. */
        for (size_t q = 0; q < total_q * 2; q += 2) {
            const uint64_t lo = random64(), hi = random64();
            const uint64x2_t v = vsetq_lane_u64(hi, vdupq_n_u64(lo), 1);
            vst1q_u64(&w[q], v);
            vst1q_u64(&g[q], v);
        }

        /* 2. the set sweep: ways+1 lines per set, direction by rep
         *    parity (anti-LRU), set-start rotating by rep (so the
         *    set at maximum pressure is not always set 0). Line j of
         *    set s = w + s*(LINE/16) + j*(STRIDE/16) in q-words. */
        const size_t sets_sweep = 4096 / line <= sets ? lines_per_page
                                                      : sets;
        for (size_t rep = 0; rep < 8; ++rep) {
            const bool forward = (rep & 1) == 0;
            const size_t set0 = (rep * 37) % sets_sweep;
            for (size_t si = 0; si < sets_sweep; ++si) {
                const size_t s = (set0 + si) % sets_sweep;
                for (size_t jj = 0; jj < nlines_per_set; ++jj) {
                    const size_t j = forward ? jj
                                             : nlines_per_set - 1 - jj;
                    const size_t qw = 2 * (s * (line / 16) + j * (stride / 16));   /* 16B q-word units -> 8B elements (x2) */
                    /* invariant guard (survives NDEBUG — the 16B-unit
                     * vs 8B-element trap the first draft fell into):
                     * w is uint64_t* so the byte address is 8*qw. */
                    if (8 * qw != s * line + j * stride) {
                        report_fail_msg("%s: address-map invariant broken "
                                        "s=%zu j=%zu qw=%zu — refusing to "
                                        "run a fictional geometry",
                                        test->id, s, j, qw);
                        return EXIT_FAILURE;
                    }
                    uint64x2_t q = vld1q_u64(&w[qw]);
#ifdef INJ1   /* one load corrupted in flight before the fold */
                    if (rep == 4 && si == 0 && jj == 0)
                        q = veorq_u64(q, vdupq_n_u64(0x0000000100000001ULL));
#endif
                    q = fold1(q);
#ifdef INJ2   /* one store dropped — the line ends one fold behind */
                    if (!(rep == 4 && si == 0 && jj == 0))
#endif
                        vst1q_u64(&w[qw], q);
                }
            }
        }

        /* 3. golden mirror: identical operator sequence, identical
         *    visit order — no arms. */
        for (size_t rep = 0; rep < 8; ++rep) {
            const bool forward = (rep & 1) == 0;
            const size_t set0 = (rep * 37) % sets_sweep;
            for (size_t si = 0; si < sets_sweep; ++si) {
                const size_t s = (set0 + si) % sets_sweep;
                for (size_t jj = 0; jj < nlines_per_set; ++jj) {
                    const size_t j = forward ? jj
                                             : nlines_per_set - 1 - jj;
                    const size_t qw = 2 * (s * (line / 16) + j * (stride / 16));   /* 16B q-word units -> 8B elements (x2) */
                    /* invariant guard (survives NDEBUG — the 16B-unit
                     * vs 8B-element trap the first draft fell into):
                     * w is uint64_t* so the byte address is 8*qw. */
                    if (8 * qw != s * line + j * stride) {
                        report_fail_msg("%s: address-map invariant broken "
                                        "s=%zu j=%zu qw=%zu — refusing to "
                                        "run a fictional geometry",
                                        test->id, s, j, qw);
                        return EXIT_FAILURE;
                    }
                    vst1q_u64(&g[qw], fold1(vld1q_u64(&g[qw])));
                }
            }
        }

        /* 4. verdict: full-window element-exact compare — verify
         *    reads of early sets are compulsory refills. */
        for (size_t q = 0; q < total_q * 2; q += 2) {
            const uint64x2_t got = vld1q_u64(&w[q]);
            const uint64x2_t want = vld1q_u64(&g[q]);
            uint64_t wb[2], gb[2];
            memcpy(wb, &got, sizeof(wb));
            memcpy(gb, &want, sizeof(gb));
            if (wb[0] != gb[0] || wb[1] != gb[1]) {
                const size_t byte_off = (q / 2) * 16;
                report_fail_msg("%s: window byte %zu (set %zu, way-slot "
                                "%zu) diverged round=%zu got=0x%016lx"
                                "%016lx want=0x%016lx%016lx — GARBAGE "
                                "(set-saturation thrash; line born "
                                "dirty, verify read is a refill of the "
                                "delivery path)",
                                test->id, byte_off,
                                (byte_off % stride) / line,
                                byte_off / stride, round,
                                (unsigned long)wb[1], (unsigned long)wb[0],
                                (unsigned long)gb[1], (unsigned long)gb[0]);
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

static int l1d_set_thrash_assoc_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(l1d_set_thrash_assoc, "L1D set-saturation / anti-LRU / burst-drain battery (0103_pattern excitation wave 3, 2026-12-16): the first battery pressing the cache's INTERNAL body rather than its interfaces — (1) SET SATURATION: ways+1 lines of the SAME set cycled via a self-probed saturation stride (sysfs cacheinfo level-1-Data geometry; self-checks sets*ways*line==size AND stride%4096==0 so VIPT VA[11:6]==PA[11:6] makes the same-set pinning real — any check failing skips honestly), 100% conflict misses with the replacement logic picking a victim every access, the rifle for a set-biased fault (the triple-event candidate signature IS a set index, PA[11:6]=1) where the window sweep is the shotgun; (2) ANTI-LRU: rep-parity forward/backward visit order + rotating set start — replacement corner states a steady stream never enters; (3) BURST DRAIN: lines born dirty (direct vst1q fill), the (W+1)-th access evicts a DIRTY victim in set-concentrated bursts (steady drain belongs to l1d_dirty_evict_storm); XOR/ADD fold inherited (CSE-proof), private mirror golden identical sequence+order, full-window element-exact verdict with set/way-slot localization, ZERO round guard, INJ1/INJ2 compile-time self-test arms never defined in meson; honest boundaries: sysfs geometry is the firmware's story, fold fixed-point coincidence ~2^-64/word, 4 KiB-page VIPT assumption disclosed")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = l1d_set_thrash_assoc_init,
    .test_run = l1d_set_thrash_assoc_run,
    .test_cleanup = l1d_set_thrash_assoc_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
