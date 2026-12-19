/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_chain_fork — B 族 3/5：分叉树链（一读拆高低位→两链并行）。
// 读值 split：高 32 位派生链 A 下一地址、低 32 位派生链 B——单读
// 双消费（比单链多一倍 ALU 消费扇出）。0203_pattern B3。

#include "dep_shared.h"

static int b3_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<dep::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 链对分布：边界 c+1<NCHAINS 下有效起点域为 [0,NCHAINS-1)——
        // 起点 self%(NCHAINS-1) + 步进 min(ncpu,NCHAINS-1)，全 worker
        // 有活（原 self 直起时 self%64==63 的 worker 连 ≤64 核主机
        // 也空转；>64 核主机高核号全空转计轮——2026-12-07 空转实录。
        // 链只读，共链无竞态）。
        for (int c = self_cpu % (dep::NCHAINS - 1);
             c + 1 < dep::NCHAINS;
             c += (st->ncpu < dep::NCHAINS - 1
                       ? st->ncpu : dep::NCHAINS - 1)) {
            // 分叉：读一次 → next 拆高低位 → 链 c（高位 &）与链 c+1
            //（低位 |）分别推进——单读双消费。
            uint64_t node_a = static_cast<uint64_t>(c) * dep::CHAIN_LEN;
            uint64_t node_b = static_cast<uint64_t>(c + 1) * dep::CHAIN_LEN;
            uint64_t next = st->nodes[node_a].tag ^ dep::MAGIC;
            node_a = (next & 0xfffULL) < dep::NODES
                   ? (next & 0xfffULL) : node_a;   // 高位扇出（域内夹逼）
            for (int j = 0; j < 8; ++j) {
                if (!dep::hop(st->nodes, node_a, self_cpu,
                              "dep_chain_fork.A", c, j)
                    || !dep::hop(st->nodes, node_b, self_cpu,
                              "dep_chain_fork.B", c + 1, j)) {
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

static int b3_finish(struct test *test)
{
    return dep::finish(test, "dep_chain_fork");
}

DECLARE_TEST(dep_chain_fork,
             "Forked dependent-load tree (B3 of the 0203 panic five-form "
             "stress family): one load's decoded value fans out into TWO "
             "parallel chains (high bits feed chain A, low bits chain B) "
             "— double the ALU consumption per single load, both chains "
             "dual-source decoded (ARM64)")
    .test_init = dep::init,
    .test_run = b3_run,
    .test_cleanup = b3_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
