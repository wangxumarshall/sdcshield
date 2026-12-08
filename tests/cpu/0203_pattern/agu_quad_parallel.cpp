/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_quad_parallel — A 族 4/5：同迭代 4 组复合寻址并行。
// AGU 吞吐压力——每循环 4 次基址+索引+移位复合读（4 基址×4 索引
// 轮换），流的复合寻址密度是 A1 的 4 倍（0203_pattern A4）。

#include "agu_shared.h"

static int a4_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<agu::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 4 组（基址，索引）并行：四条复合读背靠背（两基址寄存器轮换
        // ——指向同表：AGU 压力来自复合形态与发射密度，非区域差异）。
        uint64_t *base0 = st->elem;
        uint64_t *base1 = st->elem;
        for (int i = self_cpu; i + 3 < agu::ELEMS; i += st->ncpu) {
            uint64_t i0 = st->idx[i];
            uint64_t i1 = st->idx[i + 1];
            uint64_t i2 = st->idx[i + 2];
            uint64_t i3 = st->idx[i + 3];
            uint64_t g0, g1, g2, g3;
            __asm__ volatile(
                "ldr %0, [%4, %6, lsl #3]\n\t"
                "ldr %1, [%5, %7, lsl #3]\n\t"
                "ldr %2, [%4, %8, lsl #3]\n\t"
                "ldr %3, [%5, %9, lsl #3]"
                : "=&r" (g0), "=&r" (g1), "=&r" (g2), "=r" (g3)
                : "r" (base0), "r" (base1),
                  "r" (i0), "r" (i1), "r" (i2), "r" (i3)
                : "memory");
            if (g0 != agu::tag(i0, 0) || g1 != agu::tag(i1, 0)
                || g2 != agu::tag(i2, 0) || g3 != agu::tag(i3, 0)) {
                ++bad;
                report_fail_msg(
                    "agu_quad_parallel: quad slot %d read %016llx "
                    "%016llx %016llx %016llx — one of four parallel "
                    "compound loads wrong (cpu %d)",
                    i, (unsigned long long)g0, (unsigned long long)g1,
                    (unsigned long long)g2, (unsigned long long)g3,
                    self_cpu);
                break;
            }
        }
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int a4_finish(struct test *test)
{
    return agu::finish(test, "agu_quad_parallel");
}

DECLARE_TEST(agu_quad_parallel,
             "AGU quad-parallel compound addressing (A4 of the 0203 "
             "panic five-form stress family): four base+index+shift "
             "compound loads back-to-back per iteration (two rotating "
             "bases x four indices) — 4x the compound-load density of "
             "A1, AGU throughput pressure, per-tag immediate decode "
             "(ARM64)")
    .test_init = agu::init,
    .test_run = a4_run,
    .test_cleanup = a4_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
