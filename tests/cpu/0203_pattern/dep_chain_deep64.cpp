/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_chain_deep64 — B 族 2/5：深链 64 级（流水线满压）。
// 全链 64 跳（B1 的 8 倍深度）——依赖链流水线填满，后端满压。
// 0203_pattern B2。

#include "dep_shared.h"

static int b2_run(struct test *test, int /*cpu*/)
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
            uint64_t node = static_cast<uint64_t>(c) * dep::CHAIN_LEN;
            for (int j = 0; j < dep::CHAIN_LEN; ++j) {
                if (!dep::hop(st->nodes, node, self_cpu,
                              "dep_chain_deep64", c, j)) {
                    ++bad;
                    break;
                }
            }
            if (bad)
                break;
        }
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int b2_finish(struct test *test)
{
    return dep::finish(test, "dep_chain_deep64");
}

DECLARE_TEST(dep_chain_deep64,
             "Deep 64-hop dependent-load chain (B2 of the 0203 panic "
             "five-form stress family): the full chain depth — 8x B1 — "
             "fills the load pipeline with in-flight dependent loads "
             "(backend full-pressure), same XOR-into-next-address true "
             "dependency and dual-source decode (ARM64)")
    .test_init = dep::init,
    .test_run = b2_run,
    .test_cleanup = b2_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
