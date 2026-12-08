/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_sxtw_index — A 族 3/5：基址+32 位符号扩展索引（sxtw）。
// AGU 符号扩展器路径——w 寄存器符号扩展到 x 后复合寻址
// （0203_pattern A3）。

#include "agu_shared.h"

static int a3_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<agu::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < agu::ELEMS; i += st->ncpu) {
            // 索引经 w 寄存器（隐式 32 位截断），sxtw 符号扩展回 x。
            uint64_t w32 = st->idx[i];   // 全 64 位零垃圾；sxtw 走 w 视图
            uint64_t got;
            __asm__ volatile(
                "ldr %0, [%1, %w2, sxtw #3]"
                : "=r" (got)
                : "r" (st->elem), "r" (w32)
                : "memory");
            uint64_t want = agu::tag(st->idx[i], 0);
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "agu_sxtw_index: slot %d idx %u read %016llx want "
                    "%016llx — AGU sign-extend path wrong data (cpu %d)",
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

static int a3_finish(struct test *test)
{
    return agu::finish(test, "agu_sxtw_index");
}

DECLARE_TEST(agu_sxtw_index,
             "AGU sign-extended (sxtw) index compound addressing (A3 of "
             "the 0203 panic five-form stress family): index passed "
             "through a w-register and sign-extended back inside the "
             "addressing mode — the AGU sign-extender path, per-tag "
             "immediate decode (ARM64)")
    .test_init = agu::init,
    .test_run = a3_run,
    .test_cleanup = a3_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
