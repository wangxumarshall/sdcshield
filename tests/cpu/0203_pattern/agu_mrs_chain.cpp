/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_mrs_chain — A2 族 2/5：mrs 基址多偏移链读（一次 mrs 出基址后
// 连续多偏移 TLS 装载——基址复用形态）。0203_pattern A2-2。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int CH_ELEMS = 8192;
constexpr uint64_t CH_MAGIC = 0xA6D2ULL << 48;
struct ChState { uint64_t *table; int ncpu; uint64_t *rounds, *bad; };
static thread_local uint64_t tls_s1, tls_s2, tls_s3;   // 三偏移链槽
static inline uint64_t ch_tag(uint32_t i) { return CH_MAGIC | i; } }

static int ch_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new ChState();
    st->table = static_cast<uint64_t *>(aligned_alloc(64, 8 * CH_ELEMS));
    if (!st->table) { delete st; return -ENOMEM; }
    for (int i = 0; i < CH_ELEMS; ++i)
        st->table[i] = ch_tag(static_cast<uint32_t>(i));
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int ch_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<ChState *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    // 预计算三槽偏移（相对 tpidr 基址）。
    uint64_t b0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r" (b0));
    uint64_t o1 = reinterpret_cast<uint64_t>(&tls_s1) - b0;
    uint64_t o2 = reinterpret_cast<uint64_t>(&tls_s2) - b0;
    uint64_t o3 = reinterpret_cast<uint64_t>(&tls_s3) - b0;

    uint64_t rounds = 0, bad = 0;
    uint64_t key = random64();
    do {
        tls_s1 = random64(); tls_s2 = random64(); tls_s3 = random64();
        for (int rep = 0; rep < 64; ++rep) {
            // mrs 一次 → 基址三偏移链读（基址复用形态——① 的多槽直译）。
            uint64_t base, s1, s2, s3;
            __asm__ volatile(
                "mrs %0, tpidr_el0\n\t"
                "ldr %1, [%0, %4]\n\t"
                "ldr %2, [%0, %5]\n\t"
                "ldr %3, [%0, %6]"
                : "=&r" (base), "=&r" (s1), "=&r" (s2), "=r" (s3)
                : "r" (o1), "r" (o2), "r" (o3)
                : "memory");
            // 三种子各派生索引读 tag 表。
            uint64_t idxs[3] = { (s1 ^ key) % CH_ELEMS,
                                 (s2 ^ key) % CH_ELEMS,
                                 (s3 ^ key) % CH_ELEMS };
            for (int t = 0; t < 3; ++t) {
                uint64_t got;
                __asm__ volatile("ldr %0, [%1, %2, lsl #3]"
                                 : "=r" (got)
                                 : "r" (st->table), "r" (idxs[t])
                                 : "memory");
                if (got != ch_tag(static_cast<uint32_t>(idxs[t]))) {
                    ++bad;
                    report_fail_msg(
                        "agu_mrs_chain: rep %d tag %d idx %llu read "
                        "%016llx want %016llx (cpu %d)",
                        rep, t, (unsigned long long)idxs[t],
                        (unsigned long long)got,
                        (unsigned long long)ch_tag(
                            static_cast<uint32_t>(idxs[t])), self);
                    break;
                }
            }
            if (bad) break;
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad[self] += bad;
    return EXIT_SUCCESS;
}

static int ch_finish(struct test *test)
{
    auto *st = static_cast<ChState *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_mrs_chain: %llu bad reads (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_mrs_chain: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->table);
    delete[] st->rounds; delete[] st->bad; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_mrs_chain,
             "mrs-base multi-offset chain (A2-2 of the 0203 supplement): "
             "one mrs tpidr_el0 then THREE chained TLS loads off that "
             "single base (base-reuse form), each seed deriving its own "
             "compound-addressed tag read (ARM64)")
    .test_init = ch_init,
    .test_run = ch_run,
    .test_cleanup = ch_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
