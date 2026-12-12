/* SPDX-License-Identifier: Apache-2.0 */
//
// wr8_reload — C 族 2/5：八连写写深梯度（0203_pattern C2）。

#include "wr_shared.h"

static int c2_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<wr::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    uint64_t *z = st->zone + static_cast<size_t>(self_cpu) * wr::ZONE;

    uint64_t rnd = random64();
    uint64_t rounds = 0, bad = 0;
    do {
        if (!wr::burst<8>(z, rnd, rounds, self_cpu, "wr8_reload", st->same_slot))
            ++bad;
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int c2_finish(struct test *test)
{
    return wr::finish(test, "wr8_reload");
}

DECLARE_TEST(wr8_reload,
             "Eight-write-then-reload ring (C2 of the 0203 panic "
             "five-form stress family): the sequence-3 shape at double "
             "store depth — 8 str back-to-back then 8 ldr readback, "
             "per-slot checked (ARM64)")
    .test_init = wr::init,
    .test_run = c2_run,
    .test_cleanup = c2_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
