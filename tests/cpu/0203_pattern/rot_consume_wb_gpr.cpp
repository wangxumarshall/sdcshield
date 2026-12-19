/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb_gpr — D 族 5/5：NEON+GPR 跨域写（q 读→ALU→
// 结果同时写 NEON 区和 GPR 区）。跨域双写（0203_pattern D5）。

#include "../0203_pattern_str/rot_shared.h"

static int d5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < rot::ELEMS / 2; i += st->ncpu) {
            uint8x16_t v = vld1q_u8(st->golden + i * 16);
            v = vaddq_u8(v, vdupq_n_u8(1));
            v = vmulq_u8(v, vdupq_n_u8(3));
            // NEON 域写。
            vst1q_u8(st->buf + i * 16, v);
            // GPR 域写：首 lane 提取经 x 寄存器写第二区。
            uint64_t lane = static_cast<uint64_t>(
                vgetq_lane_u32(vreinterpretq_u32_u8(v), 0));
            memcpy(st->buf + (i + rot::ELEMS / 2) * 16, &lane, 8);
            // 标量模型。
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
            uint8_t rdN[16];
            vst1q_u8(rdN, vld1q_u8(st->buf + i * 16));
            uint64_t gpr_back;
            memcpy(&gpr_back, st->buf + (i + rot::ELEMS / 2) * 16, 8);
            uint64_t gpr_want = static_cast<uint64_t>(w[0])
                | (static_cast<uint64_t>(w[1]) << 8)
                | (static_cast<uint64_t>(w[2]) << 16)
                | (static_cast<uint64_t>(w[3]) << 24);
            if (memcmp(rdN, w, 16) != 0 || gpr_back != gpr_want) {
                ++bad;
                report_fail_msg(
                    "rot_consume_wb_gpr: unit %d cross-domain write "
                    "mismatch (NEON=%d GPR=%d, cpu %d)", i,
                    memcmp(rdN, w, 16) != 0,
                    gpr_back != gpr_want ? 1 : 0, self_cpu);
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

static int d5_finish(struct test *test)
{
    return rot::finish(test, "rot_consume_wb_gpr");
}

DECLARE_TEST(rot_consume_wb_gpr,
             "Cross-domain (NEON+GPR) read-ALU-writeback (D5 of the "
             "0203 panic five-form stress family): the NEON ALU result "
             "is stored to the NEON zone AND extracted through a GPR "
             "register into a second zone — both domains compared "
             "against the scalar model (ARM64)")
    .test_init = rot::init,
    .test_run = d5_run,
    .test_cleanup = d5_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
