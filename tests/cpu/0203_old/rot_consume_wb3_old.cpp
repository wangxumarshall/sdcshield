/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb3 — D 族 2/5：同址写回+3 级 ALU 链（消费深 3——
// vaddq→vmulq→veorq 三级链，每级结果进下一级）。0203_pattern D2。

#include "rot_shared.h"

static int d2_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < rot::ELEMS; i += st->ncpu) {
            uint8x16_t v = vld1q_u8(st->golden + i * 16);
            // 3 级消费链：add→mul→xor（每级结果进下一级）。
            v = vaddq_u8(v, vdupq_n_u8(1));
            v = vmulq_u8(v, vdupq_n_u8(3));
            v = veorq_u8(v, vdupq_n_u8(0x5A));
            vst1q_u8(st->buf + i * 16, v);
            // 标量模型（金身独立）。
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>(((w[b] + 1) * 3) ^ 0x5A);
            uint8_t rd[16];
            vst1q_u8(rd, vld1q_u8(st->buf + i * 16));
            if (memcmp(rd, w, 16) != 0) {
                ++bad;
                report_fail_msg(
                    "rot_consume_wb3: unit %d NEON vs scalar model "
                    "mismatch — 3-level consumption chain (cpu %d)",
                    i, self_cpu);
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

static int d2_finish(struct test *test)
{
    return rot::finish(test, "rot_consume_wb3");
}

DECLARE_TEST(rot_consume_wb3_old,
             "Same-address read-ALU-writeback, 3-level chain (D2 of the "
             "0203 panic five-form stress family): vaddq then vmulq then "
             "veorq — each level's result feeds the next — compared "
             "against the scalar model of the same chain (ARM64)")
    .test_init = rot::init,
    .test_run = d2_run,
    .test_cleanup = d2_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
