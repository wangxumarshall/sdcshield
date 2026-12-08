/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_big_imm — A 族 5/5：基址+大立即数偏移+索引复合混排。
// AGU 立即数偏移加法器路径 vs 索引复合路径每迭代切换——取证①的
// [x27, #0x120] 大立即数形态与②的复合形态交替（0203_pattern A5）。

#include "agu_shared.h"

// 大立即数偏移目标区：表尾保留 512 槽（偏移基点 elem+ELEMS-512）。
constexpr int AGU5_IMM_ZONE = 512;
constexpr int AGU5_BASE_OFF = agu::ELEMS - AGU5_IMM_ZONE;

static int a5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<agu::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        uint64_t *imm_base = st->elem + AGU5_BASE_OFF;
        for (int i = self_cpu; i < agu::ELEMS; i += st->ncpu) {
            uint64_t ix = st->idx[i];   // 64 位传 "r"
            // 槽 i 的复合读 + 大立即数读（偏移 = (i/4 % 512)*8 定死
            // 在 asm 里的 #0x120 原样 + 变址两条混排）。
            // imm_slot 限 [0, 475]：#0x120/8=36 槽偏移后永在 zone 内
            //（原环回只环了期望没环实际地址——表外读 bug，2026-12-07）。
            int imm_slot = (i >> 2) % (AGU5_IMM_ZONE - 36 - 1);
            uint64_t got_c, got_i;
            __asm__ volatile(
                "ldr %0, [%2, %3, lsl #3]\n\t"
                "ldr %1, [%4, #0x120]"
                : "=&r" (got_c), "=r" (got_i)
                : "r" (st->elem), "r" (ix), "r" (imm_base + imm_slot)
                : "memory");
            // 大立即数读的期望：imm_base+imm_slot+36 槽的 tag（无环回）。
            int imm_idx = imm_slot + (0x120 / 8);
            uint64_t want_c = agu::tag(ix, 0);
            uint64_t want_i = agu::tag(
                static_cast<uint32_t>(AGU5_BASE_OFF + imm_idx), 0);
            if (got_c != want_c || got_i != want_i) {
                ++bad;
                report_fail_msg(
                    "agu_big_imm: slot %d compound=%016llx/%016llx "
                    "imm=%016llx/%016llx — AGU imm-offset vs compound "
                    "switch path wrong data (cpu %d)",
                    i, (unsigned long long)got_c,
                    (unsigned long long)want_c,
                    (unsigned long long)got_i,
                    (unsigned long long)want_i, self_cpu);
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

static int a5_finish(struct test *test)
{
    return agu::finish(test, "agu_big_imm");
}

DECLARE_TEST(agu_big_imm,
             "AGU immediate-offset vs compound switch stream (A5 of the "
             "0203 panic five-form stress family): each iteration issues "
             "a base+index+shift compound load AND a #0x120 "
             "immediate-offset load (forensic sequence-1 form) back-to-"
             "back — alternating the two AGU adder paths per iteration, "
             "per-tag immediate decode (ARM64)")
    .test_init = agu::init,
    .test_run = a5_run,
    .test_cleanup = a5_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
