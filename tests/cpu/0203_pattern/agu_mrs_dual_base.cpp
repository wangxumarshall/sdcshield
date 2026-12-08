/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_mrs_dual_base — A2 族 5/5：mrs 基址与 gpr 指针基址双源交替
// （同迭代混排——系统寄存器源与通用寄存器源交替触发 AGU）。
// 0203_pattern A2-5。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int DB_ELEMS = 8192;
constexpr uint64_t DB_MAGIC = 0xA6D5ULL << 48;
struct DbState { uint64_t *table; int ncpu; uint64_t *rounds, *bad; };
static thread_local uint64_t tls_db_seed;
static inline uint64_t db_tag(uint32_t i) { return DB_MAGIC | i; } }

static int db_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new DbState();
    st->table = static_cast<uint64_t *>(aligned_alloc(64, 8 * DB_ELEMS));
    if (!st->table) { delete st; return -ENOMEM; }
    for (int i = 0; i < DB_ELEMS; ++i)
        st->table[i] = db_tag(static_cast<uint32_t>(i));
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int db_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<DbState *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t b0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r" (b0));
    uint64_t tls_off = reinterpret_cast<uint64_t>(&tls_db_seed) - b0;

    uint64_t rounds = 0, bad = 0;
    uint64_t key = random64();
    do {
        tls_db_seed = random64();
        for (int rep = 0; rep < 64; ++rep) {
            // 双源交替：mrs 基址读 TLS 种子派生索引（偶 rep）vs gpr
            // 指针基址复合读（奇 rep）——系统/通用基址源交替触发。
            uint64_t got, idx;
            if ((rep & 1) == 0) {
                uint64_t base, seed;
                __asm__ volatile(
                    "mrs %0, tpidr_el0\n\t"
                    "ldr %1, [%0, %2]"
                    : "=&r" (base), "=r" (seed)
                    : "r" (tls_off)
                    : "memory");
                idx = (seed ^ key) % DB_ELEMS;
            } else {
                idx = (random64() ^ key) % DB_ELEMS;
            }
            __asm__ volatile(
                "ldr %0, [%1, %2, lsl #3]"
                : "=r" (got)
                : "r" (st->table), "r" (idx)
                : "memory");
            if (got != db_tag(static_cast<uint32_t>(idx))) {
                ++bad;
                report_fail_msg(
                    "agu_mrs_dual_base: rep %d (src %s) idx %llu read "
                    "%016llx want %016llx (cpu %d)",
                    rep, (rep & 1) ? "gpr" : "mrs",
                    (unsigned long long)idx, (unsigned long long)got,
                    (unsigned long long)db_tag(
                        static_cast<uint32_t>(idx)), self);
                break;
            }
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad[self] += bad;
    return EXIT_SUCCESS;
}

static int db_finish(struct test *test)
{
    auto *st = static_cast<DbState *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_mrs_dual_base: %llu bad reads (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_mrs_dual_base: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->table);
    delete[] st->rounds; delete[] st->bad; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_mrs_dual_base,
             "mrs/gpr dual-base alternating stream (A2-5 of the 0203 "
             "supplement): even reps load the TLS seed through the mrs "
             "tpidr_el0 base (system-register source), odd reps use a "
             "plain gpr pointer base — the two base-source paths "
             "alternating per iteration, per-tag decode (ARM64)")
    .test_init = db_init,
    .test_run = db_run,
    .test_cleanup = db_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
