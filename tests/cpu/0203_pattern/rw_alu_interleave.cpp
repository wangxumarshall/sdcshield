/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_alu_interleave — E 族 4/5：读→ALU→写交织（E1 加 ALU 消费——
// 流量+ALU 双因子：memcpy 流量形态 + neon_rot ALU 消费合一）。
// 0203_pattern E4。

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int RWA_UNITS = 1024; }

struct RwaSt {
    uint8_t *src = nullptr;
    uint8_t *dst = nullptr;
    uint8_t *golden = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static int e4_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0) return -ENOMEM;
    auto *st = new RwaSt();
    size_t sz = RWA_UNITS * 32;
    st->src = static_cast<uint8_t *>(aligned_alloc(64, sz));
    st->dst = static_cast<uint8_t *>(aligned_alloc(64, sz));
    st->golden = static_cast<uint8_t *>(aligned_alloc(64, sz));
    if (!st->src || !st->dst || !st->golden) {
        free(st->src); free(st->dst); free(st->golden); delete st;
        return -ENOMEM;
    }
    for (size_t o = 0; o + 8 <= sz; o += 8) {
        uint64_t x = random64();
        memcpy(st->src + o, &x, 8);
    }
    // 标量模型 golden：f(b)=(b+1)*3 逐 byte（金身独立）。
    for (size_t o = 0; o < sz; ++o)
        st->golden[o] = static_cast<uint8_t>((st->src[o] + 1) * 3);
    memset(st->dst, 0, sz);
    st->ncpu = static_cast<int>(ncpu_l);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int e4_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RwaSt *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < RWA_UNITS; i += st->ncpu) {
            const uint8_t *ps = st->src + (size_t)i * 32;
            uint8_t *pd = st->dst + (size_t)i * 32;
            uint8x16_t v0, v1;
            __asm__ volatile("ldp %q0, %q1, [%2]"
                             : "=w" (v0), "=w" (v1) : "r" (ps) : "memory");
            v0 = vaddq_u8(v0, vdupq_n_u8(1));
            v1 = vaddq_u8(v1, vdupq_n_u8(1));
            v0 = vmulq_u8(v0, vdupq_n_u8(3));
            v1 = vmulq_u8(v1, vdupq_n_u8(3));
            __asm__ volatile("stp %q0, %q1, [%2]"
                             : : "w" (v0), "w" (v1), "r" (pd) : "memory");
        }
        for (int i = self_cpu; i < RWA_UNITS; i += st->ncpu) {
            if (memcmp(st->dst + (size_t)i * 32, st->golden + (size_t)i * 32,
                       32) != 0) {
                ++bad;
                report_fail_msg(
                    "rw_alu_interleave: unit %d dst != scalar model — "
                    "the ALU-consumed interleaved stream corrupted data "
                    "(cpu %d)", i, self_cpu);
                break;
            }
        }
        if (bad) break;
        for (int i = self_cpu; i < RWA_UNITS; i += st->ncpu)
            memset(st->dst + (size_t)i * 32, 0, 32);
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int e4_finish(struct test *test)
{
    auto *st = static_cast<RwaSt *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rw_alu_interleave: %llu bad units survived "
                        "(rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rw_alu_interleave: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->src); free(st->dst); free(st->golden);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rw_alu_interleave,
             "ALU-consumed interleaved read-write stream (E4 of the "
             "0203 panic five-form stress family — the two proven hit-"
             "test factors united: memcpy's throughput shape PLUS "
             "neon_rot's immediate consumption): ldp q,q, vaddq/vmulq "
             "on both vectors, stp q,q, round-end compare against the "
             "byte-wise scalar model (ARM64)")
    .test_init = e4_init,
    .test_run = e4_run,
    .test_cleanup = e4_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
