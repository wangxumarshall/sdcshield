/* SPDX-License-Identifier: Apache-2.0 */
//
// gpr_load_mlp_storm — GPR 多路高密度 Load 风暴（0203 双命中深分析
// 判别臂，纯 C++ 谱系 1/4）。
//
// 受害指令画像（docs/reports 双命中深分析）：两例 SDC 的显形点都是
// 检测器自己的 memcmp——glibc 实测主循环 4 路展开 8 条 GPR ldp 在途，
// 读 L2 驻留双缓冲（256KB），长延迟×深 MLP 窗口。本件把该窗口钉成
// 压力面本身：共享只读 8MB 随机缓冲（1M 个 uint64_t；L2/L3 驻留梯度，
// 与命中语境同域），8 槽独立累加器 + #pragma GCC unroll 8 → 编译器生
// 成背靠背 GPR
// ldr/ldp 风暴（8 路独立消费链，无依赖链头，在途深度拉满）。
//
// 纯 C++ 纪律（用户 2026-12-11 明令）：零内联汇编、零 NEON 内建——
// 与本套件 asm 钉窗族（*_vortex 等）互为判别对：若 GPR 纯 C++ 件独立
// 命中而 NEON 件不中，病灶钉 GPR 域；反之 NEON 域复活。这是有意
// 换轴（NEON 数据 → 纯 C++ 编译器生成 GPR），非笔误（0203 审阅
// 纪律第 3 条）。
//
// 双证检测面（0203 审阅建议 4 采纳）：每 TEST_LOOP 周期（全量
// 1MB——遍历域=金身域，v1 周期窗 64KB≠金身域 1MB 是逻辑 bug 已修）
// 合并 8 槽累加器与双金身（Σ 独立咬位翻，⊕ 独立咬全值替换）比对；
// 红时先复查内存（金身副本 memcmp）再报——memory clean=在途
// ldr/ldp 损坏实锤（hit2 locate 同判据），memory dirty=存储/内存路
// （hit1 永久两义在本件自动化出判决字段）。报文带 round/got/want/
// 判决字段（0203 triage 风格）。
//
// 随机性：框架 RNG（memset_random，按时间播种——满足"不固定
// seed"），命中后 -s AES:<seed> 可逐位重放（两例历史 SDC 的取证
// 闭环方法论；0203 审阅建议 3 采纳，弃 std::random_device）。
//
// 179 离线/在线双门口径见套件 README。
//
// x86 非回归：文件仅入 meson aarch64 条件块；源内非 aarch64 走
// honest SKIP（mlp 先例）。
#include "sandstone.h"

#include <cstdint>
#include <cstring>

#if !defined(__aarch64__)
static int glms_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(gpr_load_mlp_storm, "pure-C++ GPR multi-way dense load storm (0203 deep-analysis discriminator arm 1/4): the two SDC hits surfaced inside the DETECTOR's own glibc memcmp — its 4-unrolled main loop flies 8 GPR ldp loads in flight over an L2-resident 256KB pair; this test pins that exposure window as the payload itself: a shared read-only 1MB random buffer (L2/L3 residency, same domain as the hit), 8 independent accumulator slots + #pragma GCC unroll 8 driving back-to-back GPR ldr/ldp with zero dependent-chain heads (max in-flight depth); dual-evidence verify per full-buffer cycle (sum catches bit flips, xor catches full-value replacement) and ON FAIL a golden-copy memcmp re-check that AUTOMATES the hit1 verdict field — memory clean = in-flight ldr/ldp corruption proven (hit2 locate signature), memory dirty = store/memory path; ZERO inline asm, ZERO NEON intrinsics by discipline")
    .test_init = glms_skip,
    .test_run = glms_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t GLMS_BUF_ELEMS = 1 << 20;          /* 8MB (1M uint64_t) */
constexpr int     GLMS_LOOP_N   = 16;               /* TEST_LOOP body count per
                                                       * time check — N is CYCLES
                                                       * not elements (the v2 bug
                                                       * was N=1M with a 15ms
                                                       * full-buffer body: check
                                                       * interval = hours) */
}

struct GlmsData {
    uint64_t *buf;
    uint64_t *golden_copy;  /* fail-time memcmp re-check (verdict field) */
    uint64_t golden_sum;    /* Σ buf[i], natural wrap */
    uint64_t golden_xor;    /* ⊕ buf[i] */
};

static int glms_init(struct test *test)
{
    auto *d = static_cast<GlmsData *>(calloc(1, sizeof(GlmsData)));
    if (!d)
        return EXIT_FAILURE;
    d->buf = static_cast<uint64_t *>(aligned_alloc(64, GLMS_BUF_ELEMS * sizeof(uint64_t)));
    d->golden_copy = static_cast<uint64_t *>(aligned_alloc(64, GLMS_BUF_ELEMS * sizeof(uint64_t)));
    if (!d->buf || !d->golden_copy) {
        free(d->buf); free(d->golden_copy); free(d);
        return EXIT_FAILURE;
    }

    /* framework RNG (time-seeded, replayable via -s): O0203 review tip 3 */
    memset_random(d->buf, GLMS_BUF_ELEMS * sizeof(uint64_t));
    memcpy(d->golden_copy, d->buf, GLMS_BUF_ELEMS * sizeof(uint64_t));

    uint64_t s = 0, x = 0;
    for (size_t i = 0; i < GLMS_BUF_ELEMS; ++i) {
        s += d->buf[i];
        x ^= d->buf[i];
    }
    d->golden_sum = s;
    d->golden_xor = x;
    test->data = d;
    return EXIT_SUCCESS;
}

static int glms_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<GlmsData *>(test->data);
    uint64_t round = 0;

    /* full-buffer cycle: traversal domain == golden domain (the v1 bug
     * was a 64KB sub-window against an 8MB golden — deterministic red).
     * TEST_LOOP N = cycles between time checks, NOT element count. */
    TEST_LOOP(test, GLMS_LOOP_N) {
        /* 8 independent accumulator slots: 8 independent consumption
         * chains, no single reduce the compiler can fold them into */
        uint64_t s[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        uint64_t x[8] = {0, 0, 0, 0, 0, 0, 0, 0};

        const uint64_t *p = d->buf;

#pragma GCC unroll 8
        for (size_t i = 0; i < GLMS_BUF_ELEMS; i += 8) {
            /* eight independent add+xor consumers → back-to-back GPR
             * ldr/ldp in flight, zero dependent-chain heads */
            s[0] += p[i + 0]; x[0] ^= p[i + 0];
            s[1] += p[i + 1]; x[1] ^= p[i + 1];
            s[2] += p[i + 2]; x[2] ^= p[i + 2];
            s[3] += p[i + 3]; x[3] ^= p[i + 3];
            s[4] += p[i + 4]; x[4] ^= p[i + 4];
            s[5] += p[i + 5]; x[5] ^= p[i + 5];
            s[6] += p[i + 6]; x[6] ^= p[i + 6];
            s[7] += p[i + 7]; x[7] ^= p[i + 7];
        }

        uint64_t ms = 0, mx = 0;
        for (int j = 0; j < 8; ++j) {
            ms += s[j];
            mx ^= x[j];
        }
        if (ms != d->golden_sum || mx != d->golden_xor) {
            /* verdict field (O0203 review tip 4): golden-copy re-check
             * decides in-flight vs store-path — the hit1 ambiguity,
             * automated.  memcmp clean + registers wrong = in-flight. */
            const bool mem_clean = memcmp(d->buf, d->golden_copy,
                                          GLMS_BUF_ELEMS * sizeof(uint64_t)) == 0;
            report_fail_msg("%s: GPR load storm miscompare round=%lu "
                            "sum got=0x%016lx want=0x%016lx "
                            "xor got=0x%016lx want=0x%016lx "
                            "golden-copy memcmp %s — %s",
                            test->id, (unsigned long)round,
                            (unsigned long)ms, (unsigned long)d->golden_sum,
                            (unsigned long)mx, (unsigned long)d->golden_xor,
                            mem_clean ? "CLEAN" : "DIRTY",
                            mem_clean ? "IN-FLIGHT GPR ldr/ldp corruption "
                                        "(memory clean, registers wrong)"
                                      : "store/memory-path corruption "
                                        "(memory itself differs)");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int glms_cleanup(struct test *test)
{
    auto *d = static_cast<GlmsData *>(test->data);
    if (d) {
        free(d->buf);
        free(d->golden_copy);
        free(d);
    }
    return EXIT_SUCCESS;
}

DECLARE_TEST(gpr_load_mlp_storm, "pure-C++ GPR multi-way dense load storm (0203 deep-analysis discriminator arm 1/4): the two SDC hits surfaced inside the DETECTOR's own glibc memcmp — its 4-unrolled main loop flies 8 GPR ldp loads in flight over an L2-resident 256KB pair; this test pins that exposure window as the payload itself: a shared read-only 1MB random buffer (L2/L3 residency, same domain as the hit), 8 independent accumulator slots + #pragma GCC unroll 8 driving back-to-back GPR ldr/ldp with zero dependent-chain heads (max in-flight depth); dual-evidence verify per full-buffer cycle (sum catches bit flips, xor catches full-value replacement) and ON FAIL a golden-copy memcmp re-check that AUTOMATES the hit1 verdict field — memory clean = in-flight ldr/ldp corruption proven (hit2 locate signature), memory dirty = store/memory path; ZERO inline asm, ZERO NEON intrinsics by discipline")
    .test_init = glms_init,
    .test_run = glms_run,
    .test_cleanup = glms_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
