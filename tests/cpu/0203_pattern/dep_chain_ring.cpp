/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_chain_ring — B 族 4/5：环形链（尾回头，多圈轮转）。
// 每圈全链 64 跳 + 圈间终值核验（环闭合值 = 起点——链走满整环回到
// 起点的数学自检）。0203_pattern B4。

#include "dep_shared.h"

static int b4_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<dep::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 链分布：self%NCHAINS 起 + min(ncpu,NCHAINS) 步进——防
        // >NCHAINS 核主机高核号 worker 零迭代空转计轮（2026-12-07
        // 空转实录；链只读，多 worker 共链无竞态）。
        for (int c = self_cpu % dep::NCHAINS; c < dep::NCHAINS;
             c += (st->ncpu < dep::NCHAINS ? st->ncpu
                                           : dep::NCHAINS)) {
            uint64_t start = static_cast<uint64_t>(c) * dep::CHAIN_LEN;
            uint64_t node = start;
            for (int j = 0; j < dep::CHAIN_LEN; ++j) {
                if (!dep::hop(st->nodes, node, self_cpu,
                              "dep_chain_ring", c, j)) {
                    ++bad;
                    break;
                }
            }
            if (bad)
                break;
            // 环闭合核验：走满 64 跳后必须回到链头。
            if (node != start) {
                ++bad;
                report_fail_msg(
                    "dep_chain_ring: chain %d closed at %llu not start "
                    "%llu — chain corrupted mid-ring (cpu %d)",
                    c, (unsigned long long)node,
                    (unsigned long long)start, self_cpu);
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

static int b4_finish(struct test *test)
{
    return dep::finish(test, "dep_chain_ring");
}

DECLARE_TEST(dep_chain_ring,
             "Ring dependent-load chain with closure check (B4 of the "
             "0203 panic five-form stress family): full 64-hop ring then "
             "a mathematical self-check — the walk must land exactly back "
             "on the chain head; any mid-ring corruption shows up as a "
             "closure offset, dual-source decode per hop (ARM64)")
    .test_init = dep::init,
    .test_run = b4_run,
    .test_cleanup = b4_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
