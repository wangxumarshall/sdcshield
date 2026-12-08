/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_bidir_postpre — E 族 3/5：后变址+前变址混合（双向流——AGU
// post-index 与 pre-index 两种变址路径交替）。0203_pattern E3。

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int RWP_UNITS = 1024; }

struct RwpSt {
    uint8_t *src = nullptr;
    uint8_t *dst = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static int e3_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0) return -ENOMEM;
    auto *st = new RwpSt();
    size_t sz = RWP_UNITS * 32;
    st->src = static_cast<uint8_t *>(aligned_alloc(64, sz));
    st->dst = static_cast<uint8_t *>(aligned_alloc(64, sz));
    if (!st->src || !st->dst) { free(st->src); free(st->dst); delete st; return -ENOMEM; }
    for (size_t o = 0; o + 8 <= sz; o += 8) {
        uint64_t x = random64();
        memcpy(st->src + o, &x, 8);
    }
    memset(st->dst, 0, sz);
    st->ncpu = static_cast<int>(ncpu_l);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int e3_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RwpSt *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 双向流：读走后变址（指针递增），写走前变址（指针递减，
        // 从分片尾倒着写——AGU post/pre 两种变址路径交替触发）。
        for (int i = self_cpu; i < RWP_UNITS; i += st->ncpu) {
            const uint8_t *ps = st->src + (size_t)i * 32;
            uint8_t *pd = st->dst + (size_t)(i + 1) * 32;   // 分片尾后一格
            uint8x16_t v0, v1;
            // 读：post-index（读后指针 +32）——指针更新对编译器不可见
            // 就不声明（asm volatile 钉死语义本身；ps/pd 只读传递）。
            __asm__ volatile(
                "ldp %q0, %q1, [%2], #32"
                : "=w" (v0), "=w" (v1)
                : "r" (ps)
                : "memory");
            // 写：pre-index（指针 -32 后写）。
            __asm__ volatile(
                "stp %q0, %q1, [%2, #-32]!"
                :
                : "w" (v0), "w" (v1), "r" (pd)
                : "memory");
        }
        for (int i = self_cpu; i < RWP_UNITS; i += st->ncpu) {
            if (memcmp(st->dst + (size_t)i * 32, st->src + (size_t)i * 32,
                       32) != 0) {
                ++bad;
                report_fail_msg(
                    "rw_bidir_postpre: unit %d dst != src — the "
                    "bidirectional post/pre-index stream corrupted data "
                    "(cpu %d)", i, self_cpu);
                break;
            }
        }
        if (bad) break;
        for (int i = self_cpu; i < RWP_UNITS; i += st->ncpu)
            memset(st->dst + (size_t)i * 32, 0, 32);
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int e3_finish(struct test *test)
{
    auto *st = static_cast<RwpSt *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rw_bidir_postpre: %llu bad units survived "
                        "(rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rw_bidir_postpre: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->src); free(st->dst);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rw_bidir_postpre_old,
             "Bidirectional post/pre-index read-write stream (E3 of the "
             "0203 panic five-form stress family): reads advance by "
             "post-index ldp #32 while writes land by pre-index stp "
             "#-32 walking backwards — both AGU indexing-update paths "
             "alternating on one contiguous stream, round-end memcmp "
             "(ARM64)")
    .test_init = e3_init,
    .test_run = e3_run,
    .test_cleanup = e3_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
