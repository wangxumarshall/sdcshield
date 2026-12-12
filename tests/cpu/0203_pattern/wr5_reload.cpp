/* SPDX-License-Identifier: Apache-2.0 */
//
// wr5_reload — C 族 1/5：五连写→五读回（序列③取证原样保真）。
// 公告栏链核心形态：str×5→ldr×5 核对（0203_pattern C1）。

#include "wr_shared.h"

static int c1_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<wr::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    uint64_t *z = st->zone + static_cast<size_t>(self_cpu) * wr::ZONE;

    uint64_t rnd = random64();
    uint64_t rounds = 0, bad = 0;
    do {
        if (!wr::burst<5>(z, rnd, rounds, self_cpu, "wr5_reload", st->same_slot))
            ++bad;
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int c1_finish(struct test *test)
{
    return wr::finish(test, "wr5_reload");
}

DECLARE_TEST(wr5_reload,
             "Five-write-then-reload ring (C1 of the 0203 panic five-form "
             "stress family, forensic sequence-3 verbatim: five str "
             "back-to-back then five ldr reads back, all checked): the "
             "公告栏 handoff core the zero-hit family dropped — the "
             "store-was-lost detector in its original shape, per-slot "
             "write/readback compare (ARM64)")
    .test_init = wr::init,
    .test_run = c1_run,
    .test_cleanup = c1_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
