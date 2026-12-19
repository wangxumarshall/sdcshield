/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb_xaddr — D 族 3/5：异址写回（读 A 区→ALU→写 B 区）。
// 写址分离——读源与写目标不同缓冲区（0203_pattern D3）。

#include "../0203_pattern_str/rot_shared.h"

static int d3_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 读 golden 区（A）→ ALU → 写 buf 区（B）→ 轮末比对 B==模型。
        for (int i = self_cpu; i < rot::ELEMS; i += st->ncpu) {
            uint8x16_t v = vld1q_u8(st->golden + i * 16);   // 读 A
            v = vaddq_u8(v, vdupq_n_u8(1));
            v = vmulq_u8(v, vdupq_n_u8(3));
            vst1q_u8(st->buf + i * 16, v);                    // 写 B
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
            uint8_t rd[16];
            vst1q_u8(rd, vld1q_u8(st->buf + i * 16));
            if (memcmp(rd, w, 16) != 0) {
                ++bad;
                report_fail_msg(
                    "rot_consume_wb_xaddr: unit %d cross-address "
                    "writeback mismatch (cpu %d)", i, self_cpu);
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

static int d3_finish(struct test *test)
{
    return rot::finish(test, "rot_consume_wb_xaddr");
}

DECLARE_TEST(rot_consume_wb_xaddr,
             "Cross-address read-ALU-writeback (D3 of the 0203 panic "
             "five-form stress family): read from zone A, consume one "
             "ALU level, write into zone B — the write address is "
             "decoupled from the read address, B compared against the "
             "scalar model (ARM64)")
    .test_init = rot::init,
    .test_run = d3_run,
    .test_cleanup = d3_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
