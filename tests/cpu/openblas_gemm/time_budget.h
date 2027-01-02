/**
 * @file
 *
 * @copyright
 * Copyright 2026 ISCAS.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Per-call time budget for the OpenBLAS GEMM/LU family's default dimension.
 *
 * Every test in this directory runs TEST_LOOP(test, 1): the framework checks
 * the -t clock after every BLAS call, and with fracture_loop_count = 4 each
 * child process runs exactly four calls before the framework looks at the
 * clock again. The memory-adaptive default (sdc_auto_square_dim) only
 * constrains the RSS footprint, never the duration of one call. Its
 * dimension grows like threads^-1/2 (fewer threads leave more memory per
 * thread) while the cost of one call grows like dim^3, so at the defaults
 * the family could not honour its -t window (measured 2026-01-02, Kunpeng
 * 920, 128 cores, 30 GB, -t 5000): at 128 threads one call took 1.5-3 s and
 * the window ended after 5.8-7.0 s; single-threaded the default hit its
 * 8192 clamp and not a single segment finished within 60 s.
 *
 * openblas_time_budget_hi() turns the budget into the upper bound handed to
 * sdc_auto_square_dim() as its "hi" safety limit. Explicit -O / config-file
 * / env values are resolved by the caller and never reach it. The model:
 *
 *   hi(T) = dim_ref * min(2, cbrt(T_ref / T))          T_ref = 128
 *
 * dim_ref is the per-test dimension used when all 128 cores run the test
 * (see each test's *_TIME_BUDGET_DIM_REF); with it one call takes a
 * fraction of a second (0.3-0.7 s measured) and a four-call segment
 * 1.3-2.9 s, so the -t window ends within half a second of its deadline.
 * With every core busy the per-thread throughput drops roughly in
 * proportion to 1/T (the concurrent calls share memory bandwidth, the
 * packing-buffer pool and the LLC; the framework measured a ~25x slowdown
 * at 128 threads for a memory-bound solve on the same host, see
 * sdc_calibrated_dim), so keeping one call flat in time needs dim^3 ~ 1/T,
 * i.e. dim ~ T^(-1/3). The growth towards small T is clamped at 2x dim_ref:
 * single-threaded throughput is bounded by that ~25x full-core slowdown,
 * and 2x the dimension is 8x the work, so one call stays below a second
 * single-threaded as well (0.4-0.9 s measured).
 */

#ifndef OPENBLAS_GEMM_TIME_BUDGET_H
#define OPENBLAS_GEMM_TIME_BUDGET_H

#include "sdc_stress_config.h"

#include <cmath>

/* Thread count dim_ref was calibrated at (full core of the reference host). */
static constexpr int OPENBLAS_TIME_BUDGET_REF_THREADS = 128;
/* Upper bound on how far the default may grow below the reference count. */
static constexpr double OPENBLAS_TIME_BUDGET_MAX_GROWTH = 2.0;

/* Upper bound for the memory-adaptive default dimension so that one BLAS
 * call fits the time budget at the machine-wide thread count. Never below
 * lo, so the caller's [lo, hi] interval stays valid. */
static inline int openblas_time_budget_hi(int dim_ref, int lo, const char *test_id,
                                          const char *knob)
{
    int threads = sdc_total_threads();
    if (threads < 1)
        threads = 1;
    double growth = std::cbrt((double)OPENBLAS_TIME_BUDGET_REF_THREADS / (double)threads);
    if (growth > OPENBLAS_TIME_BUDGET_MAX_GROWTH)
        growth = OPENBLAS_TIME_BUDGET_MAX_GROWTH;
    int hi = (int)((double)dim_ref * growth);
    if (hi < lo)
        hi = lo;
    log_warning("[时限粒度] %s.%s: 单次调用时间预算 → 默认阶数上限 %d "
                "(%d 线程全核时默认阶数 %d, 单次调用 <1 s; 全机 %d 线程, 放大 %.2fx)",
                test_id, knob, hi, OPENBLAS_TIME_BUDGET_REF_THREADS, dim_ref,
                threads, growth);
    return hi;
}

#endif
