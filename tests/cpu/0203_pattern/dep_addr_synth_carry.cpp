/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_addr_synth_carry — B2 族 3/5：进位边界地址合成（大偏移 4KB..64KB
// 使 add 进位链真实传播——设计矩阵 B2-3 原文）。0203_pattern B2-3。
//
// 与 B2-1 同形（读值→add 合成→再装载），差异在偏移量级：B2-1 偏移
// ≤4KB（12-13 位进位），本件偏移 4KB..64KB（13..16 位）——加法器
// 进位链跨高位真实工作。64K 单元双表：off 表存大步长（MAGIC|hop，
// init 逐位随机），id 表自描述（MAGIC|下标）——合成地址落到哪格，
// 读回哪格的身价（身份即金身，同 A 族/B2-4 纪律）。每轮随机起点走
// 16 跳大步长链，尾段换起点（全 C++ 侧控制，asm 窗四指令不变）。
// asm 纪律：输出带 &（early clobber）——B2-4 实测踩雷：无 & 时 GCC
// 可把基址输入重叠进输出寄存器，add 即毁基址。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DC_N = 65536;          // 64K 单元（双表共 1MB）
constexpr uint64_t DC_MAGIC = 0xB27DULL << 48;
constexpr uint64_t DC_HOPMASK = 0xffffULL;       // hop ≤ 8191（16 位足够）
constexpr uint64_t DC_TAIL = 512;                // 最小步长 = 4KB/8
constexpr uint64_t DC_CAP = 8192 - 512;          // 上界 64KB/8（矩阵原文）
constexpr int DC_HOPS = 16;                      // 每轮走链跳数

struct DcState {
    uint64_t *off = nullptr;   // MAGIC|hop（hop ∈ [512, min(N-8-p, 8192))）
    uint64_t *id = nullptr;    // MAGIC|p（自描述身份）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};
}   // namespace

static int dc_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DcState();
    st->off = static_cast<uint64_t *>(aligned_alloc(64, 8ull * DC_N));
    st->id = static_cast<uint64_t *>(aligned_alloc(64, 8ull * DC_N));
    if (!st->off || !st->id) {
        free(st->off); free(st->id); delete st;
        return -ENOMEM;
    }
    for (int p = 0; p < DC_N; ++p)
        st->id[p] = DC_MAGIC | static_cast<uint64_t>(p);
    for (int p = 0; p < DC_N; ++p) {
        uint64_t hop = DC_TAIL;
        if (static_cast<uint64_t>(p) < DC_N - 8 - DC_TAIL) {
            // 逐位随机大步长：p+hop < N-8 保证落点恒在表内；
            // DC_CAP 把步长上界钉在 64KB（矩阵 {4K..64K} 原文）。
            uint64_t range = static_cast<uint64_t>(DC_N) - 8
                           - DC_TAIL - static_cast<uint64_t>(p);
            if (range > DC_CAP)
                range = DC_CAP;
            hop = DC_TAIL + random64() % range;
        }
        st->off[p] = DC_MAGIC | hop;
    }
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int dc_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DcState*>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    const uint64_t safe = static_cast<uint64_t>(DC_N) - 8 - DC_TAIL;
    uint64_t rounds = 0, bad = 0;
    do {
        uint64_t p = random64() % safe;
        for (int m = 0; m < DC_HOPS; ++m) {
            // asm 钉窗（B2-1 同形、偏移量级升档）：ldr tag → and 抽
            // 大步长 → add 与 id 基址合成（进位链跨 13..16 位）→
            // ldr 落点身份。
            uint64_t tag, id;
            __asm__ volatile(
                "ldr %0, [%2]\n\t"
                "and %1, %0, %3\n\t"
                "add %1, %4, %1, lsl #3\n\t"
                "ldr %1, [%1]"
                : "=&r" (tag), "=&r" (id)
                : "r" (st->off + p), "r" (DC_HOPMASK),
                  "r" (reinterpret_cast<uint64_t>(st->id) + p * 8)
                : "memory");
            // 身份即金身：合成地址落点 = p+hop 的自描述身份。
            uint64_t hop = tag & DC_HOPMASK;
            uint64_t want = DC_MAGIC | (p + hop);
            if (id != want) {
                ++bad;
                report_fail_msg(
                    "dep_addr_synth_carry: hop %d from %llu hop %llu "
                    "id-read %016llx want %016llx — carry-boundary "
                    "address synthesis wrong (cpu %d)",
                    m, (unsigned long long)p, (unsigned long long)hop,
                    (unsigned long long)id, (unsigned long long)want,
                    self);
                break;
            }
            p += hop;
            if (p >= safe)          // 尾段：落点不可再跳，换随机起点
                p = random64() % safe;
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int dc_finish(struct test *test)
{
    auto *st = static_cast<DcState*>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("dep_addr_synth_carry: %llu bad hops (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("dep_addr_synth_carry: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->off); free(st->id);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(dep_addr_synth_carry,
             "Carry-boundary address-synthesis chain (B2-3 of the 0203 "
             "supplement): same load->ALU->load form as B2-1 but the "
             "offset magnitude jumps to 4KB..64KB per the design matrix "
             "-- the adder's carry chain genuinely propagates through "
             "the high bits to compose the next load's address (ARM64)")
    .test_init = dc_init,
    .test_run = dc_run,
    .test_cleanup = dc_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
