/* SPDX-License-Identifier: Apache-2.0 */
//
// wr16_reload — C 族 3/5：十六连写极限（写侧洪流，0203_pattern C3）。

#include "wr_shared.h"

static int c3_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<wr::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    uint64_t *z = st->zone + static_cast<size_t>(self_cpu) * wr::ZONE;

    uint64_t rnd = random64();
    uint64_t rounds = 0, bad = 0;
    do {
        if (!wr::burst<16>(z, rnd, rounds, self_cpu, "wr16_reload", st->same_slot))
            ++bad;
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int c3_finish(struct test *test)
{
    return wr::finish(test, "wr16_reload");
}

DECLARE_TEST(wr16_reload,
             "Sixteen-write-then-reload ring (C3 of the 0203 panic "
             "five-form stress family): store-side flood — 16 str "
             "back-to-back then 16 ldr readback, the maximum store-depth "
             "variant of the sequence-3 shape, per-slot checked (ARM64)")
    .test_init = wr::init,
    .test_run = c3_run,
    .test_cleanup = c3_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
