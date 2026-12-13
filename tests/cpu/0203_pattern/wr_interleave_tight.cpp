/* SPDX-License-Identifier: Apache-2.0 */
//
// wr_interleave_tight — C 族 5/5：写1读1交替紧环（最小周期高频
// 写读切换——0203_pattern C5）。str→ldr→str→ldr 连续交替，写读
// 切换频率是 C1（五连写）的 5 倍。

#include "../0203_pattern_str/wr_shared.h"

static int c5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<wr::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    uint64_t *z = st->zone + static_cast<size_t>(self_cpu) * wr::ZONE;

    uint64_t rnd = random64();
    uint64_t rounds = 0, bad = 0;
    do {
        // 写1读1紧环：每槽写后立即读（40 槽/轮——轮换覆盖 ZONE 分片）。
        for (int s = 0; s < 40; ++s) {
            uint64_t v = wr::val(rnd, rounds, s);
            __asm__ volatile("str %0, [%1]" : : "r" (v),
                             "r" (z + s) : "memory");
            uint64_t got;
            __asm__ volatile("ldr %0, [%1]" : "=r" (got) : "r" (z + s)
                             : "memory");
            if (got != v) {
                ++bad;
                report_fail_msg(
                    "wr_interleave_tight: slot %d round %llu wrote "
                    "%016llx read back %016llx — tight write-read "
                    "interleave slot corrupted (cpu %d)",
                    s, (unsigned long long)rounds, (unsigned long long)v,
                    (unsigned long long)got, self_cpu);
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

static int c5_finish(struct test *test)
{
    return wr::finish(test, "wr_interleave_tight");
}

DECLARE_TEST(wr_interleave_tight,
             "Tight write-1/read-1 interleave ring (C5 of the 0203 "
             "panic five-form stress family): str then immediate ldr at "
             "the same slot, alternating — 5x the write-read switching "
             "frequency of the five-write burst, minimum-cycle "
             "store-to-load forwarding pressure, per-slot checked (ARM64)")
    .test_init = wr::init,
    .test_run = c5_run,
    .test_cleanup = c5_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
