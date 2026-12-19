/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_chain_linear8 — B 族 1/5：线性 8 级依赖链（读→ALU→读）。
// 取证②"快递链"最小形态：tag=MAGIC|next 混淆——读值 xor 即下一地址
// （真依赖），plain 双源校验。0203_pattern B1。

#include "dep_shared.h"

static int b1_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<dep::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 链分布：self%NCHAINS 起 + min(ncpu,NCHAINS) 步进——防
        // >NCHAINS 核主机高核号 worker 零迭代空转计轮（2026-12-07
        // 空转实录：本机 191 核 cpu≥64 的 66% 舰队空转、注错不红；
        // 链只读，多 worker 共链无竞态）。
        for (int c = self_cpu % dep::NCHAINS; c < dep::NCHAINS;
             c += (st->ncpu < dep::NCHAINS ? st->ncpu
                                           : dep::NCHAINS)) {
            uint64_t node = static_cast<uint64_t>(c) * dep::CHAIN_LEN;
            for (int j = 0; j < 8; ++j) {
                if (!dep::hop(st->nodes, node, self_cpu,
                              "dep_chain_linear8", c, j)) {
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

static int b1_finish(struct test *test)
{
    return dep::finish(test, "dep_chain_linear8");
}

DECLARE_TEST(dep_chain_linear8,
             "Linear 8-hop dependent-load chain with ALU consumption (B1 "
             "of the 0203 panic five-form stress family, forensic "
             "sequence-2 minimal form): each hop's tag XORs into the "
             "next address — the load value feeds the next load (true "
             "dependency chain), cross-checked against a plaintext "
             "next-pointer field (dual-source decode) (ARM64)")
    .test_init = dep::init,
    .test_run = b1_run,
    .test_cleanup = b1_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
