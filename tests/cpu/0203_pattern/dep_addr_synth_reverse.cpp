/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_addr_synth_reverse — B2 族 5/5：负偏移地址合成（sub 向后走链
// ——设计矩阵 B2-5 原文：反向链闭合校验）。0203_pattern B2-5。
//
// 与 B2-1 同族但 ALU 合成方向反转：读值是"向后距离"d，asm 用 sub 从
// 当前节点的字节地址里减去 d×8 合成上一节点地址（减法器路径）。
// 64 链 × 64 单元：链内严格降序走链（每跳 p -= d），链基槽存 d=0
// ——走到 d=0 的跳落点即自身（身份已验），即为反向链闭合，每次
// 走链都以闭合收尾校验。id 表自描述（MAGIC|下标，身份即金身）。
// asm 纪律：输出带 &（early clobber）——B2-4 实测踩雷入族规。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DR_N = 4096;             // 4096 单元（双表 64KB）
constexpr int DR_CHAIN = 64;                      // 每链 64 单元（64 链）
constexpr uint64_t DR_MAGIC = 0xB27CULL << 48;
constexpr uint64_t DR_DMASK = 0x3fULL;            // 距离域 6 位（<64）
constexpr int DR_WALKS = 4;                        // 每轮反向走链条数

struct DrState {
    uint64_t *off = nullptr;   // MAGIC|d（d=0 链基闭合槽；否则 1..p-base）
    uint64_t *id = nullptr;    // MAGIC|p（自描述身份）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};
}   // namespace

static int dr_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DrState();
    st->off = static_cast<uint64_t *>(aligned_alloc(64, 8ull * DR_N));
    st->id = static_cast<uint64_t *>(aligned_alloc(64, 8ull * DR_N));
    if (!st->off || !st->id) {
        free(st->off); free(st->id); delete st;
        return -ENOMEM;
    }
    for (int p = 0; p < DR_N; ++p)
        st->id[p] = DR_MAGIC | static_cast<uint64_t>(p);
    for (int c = 0; c < DR_N / DR_CHAIN; ++c) {
        uint64_t base = static_cast<uint64_t>(c) * DR_CHAIN;
        st->off[base] = DR_MAGIC;                 // 链基槽 d=0（闭合锚）
        for (uint64_t p = base + 1; p < base + DR_CHAIN; ++p)
            st->off[p] = DR_MAGIC | (1 + random64() % (p - base));
    }
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int dr_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DrState*>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int w = 0; w < DR_WALKS; ++w) {
            uint64_t p = random64() % DR_N;
            for (int m = 0; m < DR_CHAIN; ++m) {
                // asm 钉窗（sub 合成——读值→减法→成为地址）：
                //   ldr tag → and 抽向后距离 → sub 从当前字节地址
                //   减 d×8 合成上一节点 → ldr 落点身份。
                uint64_t tag, id;
                __asm__ volatile(
                    "ldr %0, [%2]\n\t"
                    "and %1, %0, %3\n\t"
                    "sub %1, %4, %1, lsl #3\n\t"
                    "ldr %1, [%1]"
                    : "=&r" (tag), "=&r" (id)
                    : "r" (st->off + p), "r" (DR_DMASK),
                      "r" (reinterpret_cast<uint64_t>(st->id) + p * 8)
                    : "memory");
                // 身份即金身：sub 合成落点 = p-d 的自描述身份。
                uint64_t d = tag & DR_DMASK;
                uint64_t want = DR_MAGIC | (p - d);
                if (id != want) {
                    ++bad;
                    report_fail_msg(
                        "dep_addr_synth_reverse: walk %d hop %d at %llu "
                        "d %llu id-read %016llx want %016llx — reverse "
                        "sub-synthesis wrong (cpu %d)",
                        w, m, (unsigned long long)p,
                        (unsigned long long)d,
                        (unsigned long long)id, (unsigned long long)want,
                        self);
                    break;
                }
                p -= d;
                if (d == 0)
                    break;   // 闭合：落点即链基槽（d=0，身份已验）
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

static int dr_finish(struct test *test)
{
    auto *st = static_cast<DrState*>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("dep_addr_synth_reverse: %llu bad hops (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("dep_addr_synth_reverse: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->off); free(st->id);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(dep_addr_synth_reverse,
             "Reverse (sub-based) address-synthesis chain (B2-5 of the "
             "0203 supplement): the loaded value is a backward distance "
             "SUBTRACTED from the current node's byte address to compose "
             "the previous node's address — a descending walk that closes "
             "at the chain base whose stored distance is zero; every "
             "landing verified by self-describing identity (ARM64)")
    .test_init = dr_init,
    .test_run = dr_run,
    .test_cleanup = dr_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
