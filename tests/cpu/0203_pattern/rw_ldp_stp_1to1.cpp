/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_ldp_stp_1to1 — E 族 1/5：1:1 读写交织流（memcpy 命中件原型保真）。
// ldp q0,q1 读 A → stp q0,q1 写 B 交替——连续地址流（带宽型）。
// 0203_pattern E1。

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int RW_UNITS = 2048; }   // 16B×2×2048 = 64KiB

struct RwSt {
    uint8_t *src = nullptr;
    uint8_t *dst = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static int e1_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0) return -ENOMEM;
    auto *st = new RwSt();
    st->src = static_cast<uint8_t *>(aligned_alloc(64, RW_UNITS * 32));
    st->dst = static_cast<uint8_t *>(aligned_alloc(64, RW_UNITS * 32));
    if (!st->src || !st->dst) { free(st->src); free(st->dst); delete st; return -ENOMEM; }
    for (size_t o = 0; o + 8 <= RW_UNITS * 32; o += 8) {
        uint64_t x = random64();
        memcpy(st->src + o, &x, 8);
    }
    memset(st->dst, 0, RW_UNITS * 32);
    st->ncpu = static_cast<int>(ncpu_l);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int e1_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RwSt *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 流量型：ldp→stp 交织拷贝（连续地址流——非追逐）。
        for (int i = self_cpu * 2; i + 1 < RW_UNITS * 2; i += st->ncpu * 2) {
            const uint8_t *s = st->src + (size_t)i * 16;
            uint8_t *d = st->dst + (size_t)i * 16;
            uint8x16_t v0, v1;
            __asm__ volatile(
                "ldp %q0, %q1, [%2]"
                : "=w" (v0), "=w" (v1)
                : "r" (s)
                : "memory");
            __asm__ volatile(
                "stp %q0, %q1, [%2]"
                :
                : "w" (v0), "w" (v1), "r" (d)
                : "memory");
        }
        // 轮末校验：dst 分片 == src。
        for (int i = self_cpu * 2; i + 1 < RW_UNITS * 2; i += st->ncpu * 2) {
            if (rounds == 5 && i == 0) st->dst[0] ^= 1; /*INJECT*/
            if (memcmp(st->dst + (size_t)i * 16, st->src + (size_t)i * 16,
                       32) != 0) {
                ++bad;
                report_fail_msg(
                    "rw_ldp_stp_1to1: pair %d dst != src — interleaved "
                    "copy corrupted data (cpu %d)", i, self_cpu);
                break;
            }
        }
        if (bad) break;
        // 复位 dst 分片（下轮重拷——校验面恒定）。
        for (int i = self_cpu * 2; i + 1 < RW_UNITS * 2; i += st->ncpu * 2)
            memset(st->dst + (size_t)i * 16, 0, 32);
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int e1_finish(struct test *test)
{
    auto *st = static_cast<RwSt *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rw_ldp_stp_1to1: %llu bad pairs survived (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rw_ldp_stp_1to1: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->src); free(st->dst);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rw_ldp_stp_1to1,
             "1:1 interleaved read-write stream (E1 of the 0203 panic "
             "five-form stress family — the memcpy hit-test's proven "
             "throughput shape): ldp q,q read from A then stp q,q write "
             "to B, alternating per 32B pair on a contiguous address "
             "stream (bandwidth-type, NOT a chase), round-end dst-vs-src "
             "memcmp (ARM64)")
    .test_init = e1_init,
    .test_run = e1_run,
    .test_cleanup = e1_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
