/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_double_read — E 族 2/5：双读一写（读扇入 2:1）。
// ldp×2（源 A / 源 B）→ ALU 合并（veorq）→ stp×1 写 C。
// 0203_pattern E2。

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int RWD_UNITS = 1024; }   // 32B×1024 = 32KiB

struct RwdSt {
    uint8_t *a = nullptr, *b = nullptr, *c = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static int e2_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0) return -ENOMEM;
    auto *st = new RwdSt();
    size_t sz = RWD_UNITS * 32;
    st->a = static_cast<uint8_t *>(aligned_alloc(64, sz));
    st->b = static_cast<uint8_t *>(aligned_alloc(64, sz));
    st->c = static_cast<uint8_t *>(aligned_alloc(64, sz));
    if (!st->a || !st->b || !st->c) {
        free(st->a); free(st->b); free(st->c); delete st;
        return -ENOMEM;
    }
    for (size_t o = 0; o + 8 <= sz; o += 8) {
        uint64_t x = random64();
        memcpy(st->a + o, &x, 8);
        x = random64();
        memcpy(st->b + o, &x, 8);
    }
    memset(st->c, 0, sz);
    st->ncpu = static_cast<int>(ncpu_l);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int e2_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RwdSt *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < RWD_UNITS; i += st->ncpu) {
            const uint8_t *pa = st->a + (size_t)i * 32;
            const uint8_t *pb = st->b + (size_t)i * 32;
            uint8_t *pc = st->c + (size_t)i * 32;
            uint8x16_t a0, a1, b0, b1;
            __asm__ volatile("ldp %q0, %q1, [%2]"
                             : "=w" (a0), "=w" (a1) : "r" (pa) : "memory");
            __asm__ volatile("ldp %q0, %q1, [%2]"
                             : "=w" (b0), "=w" (b1) : "r" (pb) : "memory");
            uint8x16_t c0 = veorq_u8(a0, b0);
            uint8x16_t c1 = veorq_u8(a1, b1);
            __asm__ volatile("stp %q0, %q1, [%2]"
                             : : "w" (c0), "w" (c1), "r" (pc) : "memory");
        }
        // 轮末校验：c 分片 == a^b。
        for (int i = self_cpu; i < RWD_UNITS; i += st->ncpu) {
            uint8_t want[32], got[32];
            for (int b = 0; b < 32; ++b)
                want[b] = st->a[(size_t)i * 32 + b] ^ st->b[(size_t)i * 32 + b];
            memcpy(got, st->c + (size_t)i * 32, 32);
            if (memcmp(got, want, 32) != 0) {
                ++bad;
                report_fail_msg(
                    "rw_double_read: unit %d c != a^b — double-read "
                    "merge corrupted data (cpu %d)", i, self_cpu);
                break;
            }
        }
        if (bad) break;
        for (int i = self_cpu; i < RWD_UNITS; i += st->ncpu)
            memset(st->c + (size_t)i * 32, 0, 32);
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int e2_finish(struct test *test)
{
    auto *st = static_cast<RwdSt *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rw_double_read: %llu bad units survived (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rw_double_read: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->a); free(st->b); free(st->c);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rw_double_read,
             "2:1 read-fan-in merge stream (E2 of the 0203 panic "
             "five-form stress family): two ldp q,q loads (source A and "
             "source B) merged by veorq then one stp q,q store — double "
             "the reads per store on a contiguous stream, round-end "
             "c==a^b check (ARM64)")
    .test_init = e2_init,
    .test_run = e2_run,
    .test_cleanup = e2_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
