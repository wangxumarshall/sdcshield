/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_addr_synth_dual — B2 族 4/5：双源相加合成（取证②原文直译
// add x27, x1, x20——两个装载值相加成地址）。0203_pattern B2-4。
// asm 纪律：输出必须带 &（early clobber）——输入 %6(tab) 在末条指令
// 才消费，无 & 时 GCC 可把 tab 基址重叠进输出寄存器（开发实测踩雷：
// 基址被 add 毁掉，崩溃地址=idx×9 小值 FAR）。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DUD_ELEMS = 4096;
constexpr uint64_t DUD_MAGIC = 0xB281ULL << 48;
constexpr uint64_t DUD_OFFMASK = 0x0fffULL;
struct DudState {
    uint64_t *a = nullptr, *b = nullptr, *tab = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
}; }

static int dud_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DudState();
    st->a = static_cast<uint64_t *>(aligned_alloc(64, 8 * DUD_ELEMS));
    st->b = static_cast<uint64_t *>(aligned_alloc(64, 8 * DUD_ELEMS));
    st->tab = static_cast<uint64_t *>(aligned_alloc(64, 8 * DUD_ELEMS));
    if (!st->a || !st->b || !st->tab) {
        free(st->a); free(st->b); free(st->tab); delete st;
        return -ENOMEM;
    }
    for (int i = 0; i < DUD_ELEMS; ++i) {
        uint64_t x = random64(), y = random64();
        st->a[i] = x & DUD_OFFMASK;
        st->b[i] = y & DUD_OFFMASK;
        // 自描述 tag 表：MAGIC|自身下标。合成索引落到哪格，
        // 读回哪格的身价——身份即金身（同 A 族底盘纪律）。
        st->tab[i] = DUD_MAGIC | (uint64_t)i;
    }
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int dud_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DudState*>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self; i < DUD_ELEMS; i += st->ncpu) {
            // asm 钉窗：两装载 → 相加合成 → 以合成地址装载 tag。
            uint64_t va, vb, got;
            __asm__ volatile(
                "ldr %0, [%3]\n\t"
                "ldr %1, [%4]\n\t"
                "add %2, %0, %1\n\t"
                "and %2, %2, %5\n\t"
                "ldr %2, [%6, %2, lsl #3]"
                : "=&r" (va), "=&r" (vb), "=&r" (got)
                : "r" (st->a + i), "r" (st->b + i),
                  "r" (DUD_OFFMASK), "r" (st->tab)
                : "memory");
            // 期望域重算（独立路径——标量模型）。
            uint64_t synth = (va + vb) % DUD_ELEMS;
            uint64_t want = DUD_MAGIC | synth;
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "dep_addr_synth_dual: unit %d va %llu vb %llu "
                    "synth-read %016llx want %016llx — dual-load "
                    "address-synthesis wrong (cpu %d)",
                    i, (unsigned long long)va, (unsigned long long)vb,
                    (unsigned long long)got,
                    (unsigned long long)want, self);
                break;
            }
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int dud_finish(struct test *test)
{
    auto *st = static_cast<DudState*>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("dep_addr_synth_dual: %llu bad units (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("dep_addr_synth_dual: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->a); free(st->b); free(st->tab);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(dep_addr_synth_dual,
             "Dual-load address-synthesis chain (B2-4 of the 0203 "
             "supplement — the forensic sequence-2 VERBATIM form "
             "'add x27, x1, x20'): two independent loads summed into "
             "the next load's index — two load values literally "
             "composing the address through ALU addition (ARM64)")
    .test_init = dud_init,
    .test_run = dud_run,
    .test_cleanup = dud_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
