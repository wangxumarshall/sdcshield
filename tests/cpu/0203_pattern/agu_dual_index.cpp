/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_dual_index — A 族 2/5：基址+双索引加和复合寻址。
// AGU 索引预加（add w, wa, wb）+ 复合两级——比 A1 更深的
// 索引加法树路径（0203_pattern A2）。

#include "agu_shared.h"

static int a2_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<agu::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < agu::ELEMS; i += st->ncpu) {
            // 双索引拆分：idx 拆两半，asm 内预加再复合装载。
            uint64_t ixa = st->idx[i] & 0xffffu;
            uint64_t ixb = st->idx[i] >> 16;
            uint64_t sum;
            uint64_t got;
            __asm__ volatile(
                "add %w0, %w2, %w3\n\t"
                "ldr %1, [%4, %0, lsl #3]"
                : "=&r" (sum), "=r" (got)
                : "r" (ixa), "r" (ixb), "r" (st->elem)
                : "memory");
            uint64_t want = agu::tag(st->idx[i], 0);
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "agu_dual_index: slot %d idx %u read %016llx want "
                    "%016llx — AGU dual-index path wrong data (cpu %d)",
                    i, st->idx[i], (unsigned long long)got,
                    (unsigned long long)want, self_cpu);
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

static int a2_finish(struct test *test)
{
    return agu::finish(test, "agu_dual_index");
}

DECLARE_TEST(agu_dual_index,
             "AGU dual-index pre-add compound addressing (A2 of the 0203 "
             "panic five-form stress family): index split into two halves "
             "pre-added inside the asm window then compound-loaded — a "
             "deeper AGU index-adder tree than A1's single index, "
             "per-tag immediate decode (ARM64)")
    .test_init = agu::init,
    .test_run = a2_run,
    .test_cleanup = a2_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
