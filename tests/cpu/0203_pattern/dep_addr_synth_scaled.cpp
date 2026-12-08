/* SPDX-License-Identifier: Apache-2.0 */
//
// dep_addr_synth_scaled — B2 族 2/5：缩放合成（offset 挂 lsl #3——
// 读值是单元号，须缩放后才成地址——AGU 变址缩放路径）。
// 0203_pattern B2-2。与 B2-1 同底盘，差异：tag 高位与偏移域合成后
// 经 lsl 缩放——tag 里的偏移不再直接是字节偏移而是单元号。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DS_NODES = 4096;
constexpr int DS_CHAIN = 64;
constexpr int DS_NCHAINS = DS_NODES / DS_CHAIN;
constexpr uint64_t DS_MAGIC = 0xB27FULL << 48;
constexpr uint64_t DS_OFFMASK = 0xffffULL;

struct DsState {
    uint64_t *tag = nullptr;
    uint64_t *plain = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
}; }

static int ds_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DsState();
    st->tag = static_cast<uint64_t *>(aligned_alloc(64, 8 * DS_NODES));
    st->plain = static_cast<uint64_t *>(aligned_alloc(64, 8 * DS_NODES));
    if (!st->tag || !st->plain) {
        free(st->tag); free(st->plain); delete st;
        return -ENOMEM;
    }
    for (int c = 0; c < DS_NCHAINS; ++c) {
        for (int j = 0; j < DS_CHAIN; ++j) {
            uint64_t idx = (uint64_t)c * DS_CHAIN + j;
            uint64_t nxt = (j + 1 < DS_CHAIN) ? (idx + 1)
                                              : ((uint64_t)c * DS_CHAIN);
            // tag 存链内单元号（合成时 lsl #3 缩放）。
            st->tag[idx] = DS_MAGIC | (nxt % DS_CHAIN);
            st->plain[idx] = nxt;
        }
    }
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int ds_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DsState*>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 链分布：self%NCHAINS 起 + min(ncpu,NCHAINS) 步进——防
        // >NCHAINS 核主机高核号 worker 零迭代空转计轮（2026-12-07
        // 空转实录；链只读，多 worker 共链无竞态）。
        for (int c = self % DS_NCHAINS; c < DS_NCHAINS;
             c += (st->ncpu < DS_NCHAINS ? st->ncpu
                                         : DS_NCHAINS)) {
            uint64_t node = (uint64_t)c * DS_CHAIN;
            for (int j = 0; j < DS_CHAIN; ++j) {
                // asm 钉窗：ldr tag → and 抽单元号 → add 缩放合成 → ldr 明文。
                uint64_t tag, next;
                __asm__ volatile(
                    "ldr %0, [%2]\n\t"
                    "and %1, %0, %3\n\t"
                    "add %1, %4, %1, lsl #3\n\t"
                    "ldr %1, [%1]"
                    : "=&r" (tag), "=&r" (next)
                    : "r" (st->tag + node), "r" (DS_OFFMASK),
                      "r" (reinterpret_cast<uint64_t>(st->plain) + (size_t)c * DS_CHAIN * 8)
                    : "memory");
                uint64_t off_val = tag & DS_OFFMASK;
                uint64_t expect = st->plain[(uint64_t)c * DS_CHAIN + off_val];
                if (next != expect) {
                    ++bad;
                    report_fail_msg(
                        "dep_addr_synth_scaled: chain %d hop %d off %llu "
                        "read %llu want %llu — scaled address-synthesis "
                        "wrong (cpu %d)",
                        c, j, (unsigned long long)off_val,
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

static int ds_finish(struct test *test)
{
    auto *st = static_cast<DsState*>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("dep_addr_synth_scaled: %llu bad hops (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("dep_addr_synth_scaled: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->tag); free(st->plain);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(dep_addr_synth_scaled,
             "Scaled address-synthesis chain (B2-2 of the 0203 supplement): "
             "the loaded tag is an INDEX that must be scaled by 8 (lsl "
             "#3) and added to the chain base — the AGU scaling path "
             "(ARM64)")
    .test_init = ds_init,
    .test_run = ds_run,
    .test_cleanup = ds_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
