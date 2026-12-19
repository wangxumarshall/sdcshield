// SPDX-License-Identifier: Apache-2.0
//
// dep_addr_synth — B2 族 1/5：add 地址合成链直译（读值→ALU→成为
// 下次装载的地址）。序列②本质纠偏：B 族存量是 xor 解混淆（数据变
// 换后端），本族是 ALU 输出=装载地址本体（AGU 前端地址合成路径——
// 取证② add x27, x1, x20 的真实形态）。0203_pattern B2-1。
//
// 节点存相对偏移（非绝对 next）——装载值必须经 add 与基址合成才能
// 定位下一节点。asm 钉窗：ldr offset → add base+offset → ldr [addr]。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DA_NODES = 4096;
constexpr int DA_CHAIN = 64;
constexpr int DA_NCHAINS = DA_NODES / DA_CHAIN;   // 64 条链
constexpr uint64_t DA_MAGIC = 0xB27EULL << 48;

struct DaState {
    uint64_t *off = nullptr;    // 节点偏移值（magic|offset 域）
    uint64_t *plain = nullptr;  // 明文 next（双源校验）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

}   // namespace

static int da_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DaState();
    st->off = static_cast<uint64_t *>(aligned_alloc(64, 8 * DA_NODES));
    st->plain = static_cast<uint64_t *>(aligned_alloc(64, 8 * DA_NODES));
    if (!st->off || !st->plain) {
        free(st->off); free(st->plain); delete st;
        return -ENOMEM;
    }
    // 链 c 节点 j：off = magic|（下一节点相对 c 基址的偏移）。
    // 真地址合成读走 [chain_base + (off & mask)]，其中 chain_base =
    // DA 表基址 + c*CHAIN*8——读值必须经 add 合成。
    for (int c = 0; c < DA_NCHAINS; ++c) {
        uint64_t base = static_cast<uint64_t>(c) * DA_CHAIN;
        for (int j = 0; j < DA_CHAIN; ++j) {
            uint64_t idx = base + static_cast<uint64_t>(j);
            uint64_t nxt = (j + 1 < DA_CHAIN) ? (idx + 1) : base;
            // 偏移 = 下一节点在本链内的槽位（合成：表基址+链偏移+off）。
            st->off[idx] = DA_MAGIC | (nxt - base);   // 链内相对偏移
            st->plain[idx] = nxt;                       // 明文绝对号
        }
    }
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int da_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DaState*>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 链分布：self%NCHAINS 起 + min(ncpu,NCHAINS) 步进——防
        // >NCHAINS 核主机高核号 worker 零迭代空转计轮（2026-12-07
        // 空转实录：同一注错 cpu150 PASS vs cpu5 RED 铁证；链只读，
        // 多 worker 共链无竞态）。
        for (int c = self % DA_NCHAINS; c < DA_NCHAINS;
             c += (st->ncpu < DA_NCHAINS ? st->ncpu
                                         : DA_NCHAINS)) {
            // 合成链：tag 读值（magic|off）→ add 与链基址合成 → 真装载。
            uint64_t node = static_cast<uint64_t>(c) * DA_CHAIN;
            for (int j = 0; j < DA_CHAIN; ++j) {
                // asm 钉窗（读值→ALU→成为下次装载的地址——合成链本体）：
                //   ldr tag → and 抽链内偏移 → add 与链基址合成 → ldr 明文。
                // 操作数编号（0-1 out，2-5 in）——五操作数两出两入一常量。
                uint64_t tag, next;
                __asm__ volatile(
                    "ldr %0, [%2]\n\t"
                    "and %1, %0, %3\n\t"
                    "add %1, %4, %1, lsl #3\n\t"
                    "ldr %1, [%1]"
                    : "=&r" (tag), "=&r" (next)
                    : "r" (st->off + node), "r" (0x0fffULL),
                      "r" (reinterpret_cast<uint64_t>(st->plain)
                            + (size_t)c * DA_CHAIN * 8)
                    : "memory");
                // 校验：合成地址读到的必须是下一节点的明文（plain[abs]）。
                uint64_t chain_base_idx =
                    static_cast<uint64_t>(c) * DA_CHAIN;
                uint64_t off_val = tag & 0x0fffULL;
                uint64_t expect = st->plain[chain_base_idx + off_val];
                if (next != expect) {
                    ++bad;
                    report_fail_msg(
                        "dep_addr_synth: chain %d hop %d node %llu "
                        "synth-read %llu want %llu — address-synthesis "
                        "chain wrong (cpu %d)",
                        c, j, (unsigned long long)node,
                        (unsigned long long)next,
                        (unsigned long long)expect, self);
                    break;
                }
                node = expect;
            }
            if (bad) break;
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int da_finish(struct test *test)
{
    auto *st = static_cast<DaState*>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("dep_addr_synth: %llu bad hops (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("dep_addr_synth: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->off); free(st->plain);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(dep_addr_synth,
             "Address-synthesis dependent chain (B2-1 of the 0203 "
             "supplement — the forensic sequence-2 form CORRECTED: the "
             "ALU output IS the next load's address, AGU front-end "
             "synthesis, not the B-family's XOR-decode data transform): "
             "each node's tag is a chain-relative offset that must be "
             "ADDED to the chain base to locate the next node — the "
             "loaded value literally becomes the address (ARM64)")
    .test_init = da_init,
    .test_run = da_run,
    .test_cleanup = da_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
