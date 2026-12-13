/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb_dual — D 族 4/5：读一写双（读 q→ALU→写两处不同址），
// 即时化改造版（深度窗）：写扇出 P/Q 双写→4 条 ALU 填充→双读回
// ——转发窗距离第三档（与 D1 零距、D2 隔 1 构成三档咬合窗扫描）。
// 0203_pattern D4。

#include "../0203_pattern_str/rot_shared.h"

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
            // 标量模型先算（金身独立路径；挪出写→读窗）。
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
            uint8x16_t v = vld1q_u8(st->golden + i * 16);
            v = vaddq_u8(v, vdupq_n_u8(1));
            v = vmulq_u8(v, vdupq_n_u8(3));
            // asm 钉窗（深度窗）：双写 P/Q→4 条 ALU 填充→双读回。
            // 早覆盖核算：rbp 在 %5(Q址) 末读前即写（&）；填充输出 f
            // 在两地址末读前即写（&）；rbq 末拍写（无需）。
            uint8x16_t rbp, rbq, f;
            __asm__ volatile(
                "str %q3, [%4]\n\t"
                "str %q3, [%5]\n\t"
                "add %2.16b, %3.16b, %6.16b\n\t"
                "mul %2.16b, %2.16b, %7.16b\n\t"
                "eor %2.16b, %2.16b, %8.16b\n\t"
                "add %2.16b, %2.16b, %9.16b\n\t"
                "ldr %q0, [%4]\n\t"
                "ldr %q1, [%5]"
                : "=&w" (rbp), "=w" (rbq), "=&w" (f)
                : "w" (v), "r" (P + i * 16), "r" (Q + i * 16),
                  "w" (vdupq_n_u8(2)), "w" (vdupq_n_u8(5)),
                  "w" (vdupq_n_u8(0x3C)), "w" (vdupq_n_u8(7))
                : "memory");
            uint8_t rdP[16], rdQ[16];
            vst1q_u8(rdP, rbp);
            vst1q_u8(rdQ, rbq);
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

DECLARE_TEST(rot_consume_wb_dual,
             "Dual-fanout read-ALU-writeback (D4 of the 0203 panic "
             "five-form stress family): one read, one ALU level, the "
             "result stored to TWO different addresses (P and Q) — both "
             "compared against the scalar model (ARM64)")
    .test_init = rot::init,
    .test_run = d4_run,
    .test_cleanup = d4_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
