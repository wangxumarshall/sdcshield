/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb_dual — D 族 4/5：读一写双（读 q→ALU→写两处不同址）。
// 写扇出——同一 ALU 结果写 P 和 Q 两个不同地址（0203_pattern D4）。

#include "rot_shared.h"

static int d4_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // P 区 = buf 前半，Q 区 = buf 后半。
    uint8_t *P = st->buf;
    uint8_t *Q = st->buf + rot::ELEMS / 2 * 16;
    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < rot::ELEMS / 2; i += st->ncpu) {
            uint8x16_t v = vld1q_u8(st->golden + i * 16);
            v = vaddq_u8(v, vdupq_n_u8(1));
            v = vmulq_u8(v, vdupq_n_u8(3));
            vst1q_u8(P + i * 16, v);    // 写 P
            vst1q_u8(Q + i * 16, v);    // 写 Q（扇出第二写）
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
            uint8_t rdP[16], rdQ[16];
            vst1q_u8(rdP, vld1q_u8(P + i * 16));
            vst1q_u8(rdQ, vld1q_u8(Q + i * 16));
            if (memcmp(rdP, w, 16) != 0 || memcmp(rdQ, w, 16) != 0) {
                ++bad;
                report_fail_msg(
                    "rot_consume_wb_dual: unit %d dual-write mismatch "
                    "(P=%d Q=%d, cpu %d)", i,
                    memcmp(rdP, w, 16) != 0, memcmp(rdQ, w, 16) != 0,
                    self_cpu);
                break;
            }
        }
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int d4_finish(struct test *test)
{
    return rot::finish(test, "rot_consume_wb_dual");
}

DECLARE_TEST(rot_consume_wb_dual_old,
             "Dual-fanout read-ALU-writeback (D4 of the 0203 panic "
             "five-form stress family): one read, one ALU level, the "
             "result stored to TWO different addresses (P and Q) — both "
             "compared against the scalar model (ARM64)")
    .test_init = rot::init,
    .test_run = d4_run,
    .test_cleanup = d4_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
