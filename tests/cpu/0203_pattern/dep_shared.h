// dep_shared.h — B 族五件共享底盘（0203_pattern 工程）。
// 真依赖链：节点 tag = MAGIC|next_idx（混淆）——读值 xor 即得下一地址；
// pad[0] 存 next 明文——双源校验（混淆值与明文独立比对）。
#ifndef DEP_SHARED_H
#define DEP_SHARED_H

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace dep {

constexpr int NODES = 4096;
constexpr int CHAIN_LEN = 64;
constexpr int NCHAINS = NODES / CHAIN_LEN;   // 64 条链
constexpr uint64_t MAGIC = 0xB17DULL << 48;  // 高 16 位魔数

struct Node {
    uint64_t tag;    // MAGIC | next_idx（读值 xor 即下一地址——真依赖）
    uint64_t plain;  // next_idx 明文（双源校验的另一源）
    uint64_t pad[6]; // 64B 一行一节点
};

struct State {
    Node *nodes = nullptr;
    int   ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline int init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new State();
    st->nodes = static_cast<Node *>(aligned_alloc(64,
        sizeof(Node) * NODES));
    if (!st->nodes) {
        delete st;
        return -ENOMEM;
    }
    // 链 c：节点 j 的 next = 链内 j+1（链尾回链头）。tag=混淆(next)、
    // plain=next 明文。校验：(tag^MAGIC)==plain 且链走向符合分区。
    for (int c = 0; c < NCHAINS; ++c) {
        for (int j = 0; j < CHAIN_LEN; ++j) {
            int idx = c * CHAIN_LEN + j;
            int nxt = (j + 1 < CHAIN_LEN) ? (idx + 1) : (c * CHAIN_LEN);
            st->nodes[idx].tag = MAGIC | static_cast<uint64_t>(nxt);
            st->nodes[idx].plain = static_cast<uint64_t>(nxt);
            st->nodes[idx].pad[0] = 0;
        }
    }
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

// 单跳校验+推进（B 族共用）：读 tag → xor 得 next → 与 plain 比对。
// 返回 false = 坏值已报；node 更新为下一节点号。
static inline bool hop(const Node *nodes, uint64_t &node, int cpu,
                       const char *id, int chain, int j)
{
    uint64_t got;
    __asm__ volatile(
        "ldr %0, [%1]"
        : "=r" (got)
        : "r" (&nodes[node].tag)
        : "memory");
    uint64_t next = got ^ MAGIC;   // ALU 消费：读值决定下一地址
    if (next != nodes[node].plain || (next >> 20) != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "%s: chain %d hop %d node %llu tag %016llx → next %llu "
                 "vs plain %llu — dependent-chain hop returned wrong "
                 "data (cpu %d)",
                 id, chain, j, (unsigned long long)node,
                 (unsigned long long)got, (unsigned long long)next,
                 (unsigned long long)nodes[node].plain, cpu);
        report_fail_msg("%s", msg);
        return false;
    }
    node = next;
    return true;
}

static inline int finish(struct test *test, const char *id)
{
    auto *st = static_cast<State *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("%s: %llu bad hops survived to cleanup "
                        "(rounds=%llu)", id, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("%s: no rounds at all", id);
        ret = EXIT_FAILURE;
    }

    free(st->nodes);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

} // namespace dep

#endif
