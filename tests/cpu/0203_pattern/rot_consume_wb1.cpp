/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb1 — D 族 1/5：同址写回+1 级 ALU（命中件最小保真），
// 即时化改造版（零距窗）：读 q→vaddq/vmulq（1 级）→str 同址→
// 零距读回（写回与读回相邻指令——转发窗内秒咬，11-01 命中配方）。
// 标量模型先算、后比对（模型计算挪出写→读窗，窗距保持零）。
// 0203_pattern D1。

#include "../0203_pattern_str/rot_shared.h"

namespace rot {
// 源副本（init 存第三块：复位用原始随机源）。
// 0 号槽约定：State::golden 是 f(src) 模型；复位源另存 State 内
// 需要 struct 扩展——此处用独立全局不行（多 TU）。改：D1 自带
// 简化底盘（src 存 golden 后半区）——见 run。
}

static int d1_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // D1 简化校验循环：每 worker 处理自己分片。
    // 流程（每单元）：从 golden 读 f(x) → 再算 f(f(x)) 的 NEON 写回
    // → 与标量 f(f(x)) 模型比对（模型在 run 内标量重算——金身独立）。
    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < rot::ELEMS; i += st->ncpu) {
            // 标量模型先算（金身独立路径；挪出写→读窗）。
            uint8_t w[16];
            memcpy(w, st->golden + i * 16, 16);
            for (int b = 0; b < 16; ++b)
                w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
            // NEON 读→ALU（1 级）→写回→零距读回（asm 钉窗：store 与
            // load 背靠背——转发窗最浅档；模型已在窗外；输入地址与
            // 输出同拍读写，无需 early clobber）。
            uint8x16_t v = vld1q_u8(st->golden + i * 16);   // 读 f(x)
            v = vaddq_u8(v, vdupq_n_u8(1));                  // ALU
            v = vmulq_u8(v, vdupq_n_u8(3));
            uint8x16_t rb;
            __asm__ volatile(
                "str %q1, [%2]\n\t"
                "ldr %q0, [%2]"
                : "=w" (rb)
                : "w" (v), "r" (st->buf + i * 16)
                : "memory");
            uint8_t rd[16];
            vst1q_u8(rd, rb);
            if (memcmp(rd, w, 16) != 0) {
                ++bad;
                report_fail_msg(
                    "rot_consume_wb1: unit %d NEON %02x%02x vs scalar "
                    "%02x%02x — read-ALU-writeback disagrees with the "
                    "scalar model (cpu %d)",
                    i, rd[0], rd[1],
                    w[0], w[1],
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

static int d1_finish(struct test *test)
{
    return rot::finish(test, "rot_consume_wb1");
}

DECLARE_TEST(rot_consume_wb1,
             "Same-address read-ALU-writeback, 1-level consumption (D1 "
             "of the 0203 panic five-form stress family — the neon_rot "
             "hit-test's proven shape, minimal form): NEON ldr q, one "
             "vaddq/vmulq consumption level, str q back to the same "
             "slot, per-unit compare against an independently recomputed "
             "scalar model (ARM64)")
    .test_init = rot::init,
    .test_run = d1_run,
    .test_cleanup = d1_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
