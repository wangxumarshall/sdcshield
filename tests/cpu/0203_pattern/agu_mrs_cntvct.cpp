/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_mrs_cntvct — A2 族 4/5：cntvct 系统寄存器出基址偏移（非 TLS
// 的第二用户态源——计数器低位做时间演化偏移）。0203_pattern A2-4。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int CV_ELEMS = 8192;
constexpr uint64_t CV_MAGIC = 0xA6D4ULL << 48;
struct CvState { uint64_t *table; int ncpu; uint64_t *rounds, *bad; };
static inline uint64_t cv_tag(uint32_t i) { return CV_MAGIC | i; } }

static int cv_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new CvState();
    st->table = static_cast<uint64_t *>(aligned_alloc(64, 8 * CV_ELEMS));
    if (!st->table) { delete st; return -ENOMEM; }
    for (int i = 0; i < CV_ELEMS; ++i)
        st->table[i] = cv_tag(static_cast<uint32_t>(i));
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int cv_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<CvState *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int rep = 0; rep < 64; ++rep) {
            // cntvct（虚拟计数器——EL0 可读）+ 掩码低位做复合寻址偏移。
            uint64_t cnt = 0, got = 0;
            uint64_t mask = CV_ELEMS - 1;
            __asm__ volatile(
                "mrs %0, cntvct_el0\n\t"
                "and %0, %0, %3\n\t"
                "ldr %1, [%2, %0, lsl #3]"
                : "+&r" (cnt), "=r" (got)
                : "r" (st->table), "r" (mask)
                : "memory");
            uint64_t idx = cnt & mask;
            if (got != cv_tag(static_cast<uint32_t>(idx))) {
                ++bad;
                report_fail_msg(
                    "agu_mrs_cntvct: rep %d idx %llu read %016llx want "
                    "%016llx — cntvct-base compound load wrong (cpu %d)",
                    rep, (unsigned long long)idx,
                    (unsigned long long)got,
                    (unsigned long long)cv_tag(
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

static int cv_finish(struct test *test)
{
    auto *st = static_cast<CvState *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_mrs_cntvct: %llu bad reads (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_mrs_cntvct: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->table);
    delete[] st->rounds; delete[] st->bad; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_mrs_cntvct,
             "cntvct-base compound addressing (A2-4 of the 0203 supplement): "
             "the SECOND user-readable system register (cntvct_el0 — a "
             "NON-TLS source) produces the offset: its low bits masked "
             "into the compound index — a time-evolving (uncontrollable) "
             "offset source, per-tag decode (ARM64)")
    .test_init = cv_init,
    .test_run = cv_run,
    .test_cleanup = cv_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
