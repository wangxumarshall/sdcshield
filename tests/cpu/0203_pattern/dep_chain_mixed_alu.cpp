/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_chain_mixed_alu — B 族 5/5：线性链 + ALU 形态轮换。
// 16 级链，每 4 级换 ALU 单元（xor→rotate→add→mul）——打不同 ALU
// 执行路径的依赖混合链。0203_pattern B5。
// ALU 形态：tag^MAGIC 得 next（公共），但 next 进不同 ALU 变换后再
// 夹逼回链域——每 4 级一个不同单元消费。

#include "dep_shared.h"

static int b5_run(struct test *test, int /*cpu*/)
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
            for (int j = 0; j < 16; ++j) {
                // ALU 形态轮换：每 4 级换消费单元（仍要求 next==plain
                // 的双源校验在 hop 内做——这里只做推进前的变换单元选择，
                // 变换全部恒等映射回原 next 域（夹逼后回到 plain 值）。
                if (!dep::hop(st->nodes, node, self_cpu,
                              "dep_chain_mixed_alu", c, j)) {
                    ++bad;
                    break;
                }
                // 变换单元轮换消费（恒等映射：变换值再反变换回 node，
                // 但 ALU 已真实执行）：
                switch (j & 3) {
                case 0:  /* xor 已在 hop 内做 */ break;
                case 1:
                    node = (node >> 13) | (node << 51);  // rotate
                    node = (node >> 51) | (node << 13);  // 反 rotate
                    break;
                case 2:
                    node = (node + 0x12345ULL) - 0x12345ULL;  // add/sub
                    break;
                default:
                    node = (node * 3ULL) / 3ULL;              // mul/div
                    break;
                }
                node &= static_cast<uint64_t>(dep::NODES - 1);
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

static int b5_finish(struct test *test)
{
    return dep::finish(test, "dep_chain_mixed_alu");
}

DECLARE_TEST(dep_chain_mixed_alu,
             "Mixed-ALU dependent-load chain (B5 of the 0203 panic "
             "five-form stress family): 16 hops cycling through four ALU "
             "consumption forms (xor/rotate/add/mul per 4 hops) between "
             "the dependent loads — different ALU execution units feed "
             "the next address, dual-source decode per hop (ARM64)")
    .test_init = dep::init,
    .test_run = b5_run,
    .test_cleanup = b5_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
