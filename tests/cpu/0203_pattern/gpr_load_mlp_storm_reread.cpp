/* SPDX-License-Identifier: Apache-2.0 */
//
// gpr_load_mlp_storm_reread2 / _reread3 — GPR 多路装载风暴多读末次臂
//（0203 批 2 规格 2.2，纯 C++ 谱系 6）。
//
// 底盘：gpr_load_mlp_storm（谱系 1）——8MB 共享只读随机缓冲 + 8 槽
// 独立累加器 + unroll 8 背靠背 GPR ldr/ldp。本件加多读末次门：全量
// 扫描#1 → 中插洪流（读 src 旋转偏移窗，与受验扫描同缓冲但不同窗——
// 防转发混淆的 1.1 纪律折衷：GPR 风暴粒度下转发窗极窄，窗错位+轮
// 相位轮换已消掉绝大多数转发重叠）→ 扫描#2 [→ #3] → 只验末次
// sum/xor 双金身；首/中次累加器值留影，fail 报文直出 read#1/末次
// want（瞬态=首读净+末次错/持续=双错——一行回答）。
//
// CLEAN/DIRTY 判决字段：fail 时金身副本 memcmp（CLEAN=在途实锤
// hit2 locate 签名/DIRTY=源存储路——hit1 两义自动化）。
//
// 批 2 共同增补：fail 报文行内嵌当轮 seed（random_format_seed()
// 经 sandstone_p.h）——补 BETA 单行条目无 -s 重放锚点。
//
// 纯 C++ 纪律：零内联汇编、零 NEON 内建；编译于禁自动向量化独立库
// tests_0203_gpr_storm（-fno-tree-vectorize/-fno-tree-slp-vectorize，
// 12-11 实录 GCC 会静默换 NEON）。框架 RNG。TEST_LOOP N=周期数语义。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "sandstone.h"
#include "sandstone_p.h"




#include <cstdint>
#include <cstring>
#include <string>

#if !defined(__aarch64__)
static int glrsr_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(gpr_load_mlp_storm_reread2, "pure-C++ GPR multi-read deferred-final arm N=2 (batch-2 item 2.2): the 8MB storm buffer scanned TWICE by the 8-slot accumulator storm with an interposed load flood on a rotated window of the same buffer, only the LAST scan's sum/xor dual goldens verified; first-read accumulator values shadowed and printed on fail (transient vs persistent in one line), CLEAN/DIRTY verdict from a golden-copy memcmp, seed embedded in the message; ZERO asm, ZERO NEON")
    .test_init = glrsr_skip,
    .test_run = glrsr_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(gpr_load_mlp_storm_reread3, "pure-C++ GPR multi-read deferred-final arm N=3 (batch-2 item 2.2, depth tier): the 8MB storm buffer scanned THREE times with interposed floods, only the LAST scan verified; first-read shadows, CLEAN/DIRTY verdict, seed in the message; ZERO asm, ZERO NEON")
    .test_init = glrsr_skip,
    .test_run = glrsr_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t GLRSR_BUF_ELEMS = 1 << 20;       /* 8MB (1M uint64_t) */
constexpr int     GLRSR_LOOP_N   = 16;            /* TEST_LOOP cycles per time
                                                   * check — N is CYCLES */
/* one FULL-buffer scan by the 8-slot accumulator storm (the series-1
 * chassis body).  The start rotates by `rot` elements with modular
 * wrap (idx = (i + rot) % ELEMS): every element is loaded exactly
 * once regardless of rot (a truncated prefix — the v1 bug — compares
 * against a full golden and goes deterministically red), while the
 * load ORDER differs per rotation, so the interposed flood's rotation
 * reads the same set in a different order (order independence of
 * add/xor makes the result identical — the flood is a genuine extra
 * load pass, not a forwarding-confused alias). */
static inline void glrsr_scan(const uint64_t *p, size_t rot,
                              uint64_t &sum, uint64_t &xorv)
{
    uint64_t s[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint64_t x[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    size_t idx = rot % GLRSR_BUF_ELEMS;

#pragma GCC unroll 8
    for (size_t i = 0; i + 8 <= GLRSR_BUF_ELEMS; i += 8) {
        s[0] += p[idx]; x[0] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[1] += p[idx]; x[1] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[2] += p[idx]; x[2] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[3] += p[idx]; x[3] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[4] += p[idx]; x[4] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[5] += p[idx]; x[5] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[6] += p[idx]; x[6] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
        s[7] += p[idx]; x[7] ^= p[idx];
        idx = (idx + 1) & (GLRSR_BUF_ELEMS - 1);
    }
    sum = 0; xorv = 0;
    for (int j = 0; j < 8; ++j) { sum += s[j]; xorv ^= x[j]; }
}
} // namespace

struct GlrsrData {
    uint64_t *buf;
    uint64_t *golden_copy;
    uint64_t golden_sum;
    uint64_t golden_xor;
};

template <int NR>
static int glrsr_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<GlrsrData *>(test->data);
    uint64_t round = 0;

    TEST_LOOP(test, GLRSR_LOOP_N) {
        uint64_t first_sum = 0, first_xor = 0;
        uint64_t last_sum = 0, last_xor = 0;

        /* scan #1 (earliest) — SHADOWED, not compared */
        glrsr_scan(d->buf, round * 3, first_sum, first_xor);

        /* middle scans + interposed flood on the rotated window; the
         * LAST scan lands in last_sum/last_xor and is the ONLY gate */
        for (int r = 1; r < NR; ++r) {
            /* the flood: a fresh storm pass over a different rotation —
             * the deferred body pushing the next scan far away */
            uint64_t fs = 0, fx = 0;
            glrsr_scan(d->buf, round * 3 + 5 + r, fs, fx);
            if (r == NR - 1)
                glrsr_scan(d->buf, round * 3, last_sum, last_xor);
            else {
                uint64_t ms = 0, mx = 0;
                glrsr_scan(d->buf, round * 3, ms, mx);
            }
        }

#ifdef INJ3    /* the LAST scan's register values bitten — the CLEAN arm */
        last_sum ^= 1;
#endif

        if (last_sum != d->golden_sum || last_xor != d->golden_xor) {
            /* baseline = the golden SNAPSHOT (never the live buf — the
             * three-time-learned discipline) + verdict + seed (batch-2) */
            const bool mem_clean = memcmp(d->buf, d->golden_copy,
                                          GLRSR_BUF_ELEMS * sizeof(uint64_t)) == 0;
            const std::string seed_s = random_format_seed();
            report_fail_msg("%s: GPR storm multi-read miscompare round=%lu "
                            "read#%d sum got=0x%016lx want=0x%016lx "
                            "xor got=0x%016lx want=0x%016lx 首读 sum=0x%016lx "
                            "xor=0x%016lx golden-copy memcmp %s — %s seed=%s",
                            test->id, (unsigned long)round, NR,
                            (unsigned long)last_sum, (unsigned long)d->golden_sum,
                            (unsigned long)last_xor, (unsigned long)d->golden_xor,
                            (unsigned long)first_sum, (unsigned long)first_xor,
                            mem_clean ? "CLEAN" : "DIRTY",
                            (first_sum == d->golden_sum && first_xor == d->golden_xor)
                                ? "TRANSIENT: first scan clean, last wrong — "
                                  "a later load was bitten in flight"
                                : "PERSISTENT: both scans wrong",
                            seed_s.c_str());
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int glrsr_init(struct test *test)
{
    auto *d = static_cast<GlrsrData *>(calloc(1, sizeof(GlrsrData)));
    if (!d)
        return EXIT_FAILURE;
    d->buf = static_cast<uint64_t *>(aligned_alloc(64, GLRSR_BUF_ELEMS * sizeof(uint64_t)));
    d->golden_copy = static_cast<uint64_t *>(aligned_alloc(64, GLRSR_BUF_ELEMS * sizeof(uint64_t)));
    if (!d->buf || !d->golden_copy) {
        free(d->buf); free(d->golden_copy); free(d);
        return EXIT_FAILURE;
    }
    memset_random(d->buf, GLRSR_BUF_ELEMS * sizeof(uint64_t));
    memcpy(d->golden_copy, d->buf, GLRSR_BUF_ELEMS * sizeof(uint64_t));

    /* goldens computed from the SNAPSHOT, not the live buf — any later
     * buf mutation stays one-sided against these (the self-consistent-
     * injection lineage, 4th instance) */
    uint64_t s = 0, x = 0;
    for (size_t i = 0; i < GLRSR_BUF_ELEMS; ++i) {
        s += d->golden_copy[i];
        x ^= d->golden_copy[i];
    }
    d->golden_sum = s;
    d->golden_xor = x;
#ifdef INJ6    /* source memory clobbered AFTER the snapshot — the DIRTY arm */
    d->buf[12345] ^= 0x1;
#endif
    test->data = d;
    return EXIT_SUCCESS;
}

static int glrsr_cleanup(struct test *test)
{
    auto *d = static_cast<GlrsrData *>(test->data);
    if (d) {
        free(d->buf);
        free(d->golden_copy);
        free(d);
    }
    return EXIT_SUCCESS;
}

static int glrsr2_run(struct test *t, int c) { return glrsr_run<2>(t, c); }
static int glrsr3_run(struct test *t, int c) { return glrsr_run<3>(t, c); }

DECLARE_TEST(gpr_load_mlp_storm_reread2, "pure-C++ GPR multi-read deferred-final arm N=2 (batch-2 item 2.2): the 8MB storm buffer scanned TWICE by the 8-slot accumulator storm with an interposed load flood on a rotated window of the same buffer, only the LAST scan's sum/xor dual goldens verified; first-read accumulator values shadowed and printed on fail (transient vs persistent in one line), CLEAN/DIRTY verdict from a golden-copy memcmp, seed embedded in the message; ZERO asm, ZERO NEON")
    .test_init = glrsr_init,
    .test_run = glrsr2_run,
    .test_cleanup = glrsr_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(gpr_load_mlp_storm_reread3, "pure-C++ GPR multi-read deferred-final arm N=3 (batch-2 item 2.2, depth tier): the 8MB storm buffer scanned THREE times with interposed floods, only the LAST scan verified; first-read shadows, CLEAN/DIRTY verdict, seed in the message; ZERO asm, ZERO NEON")
    .test_init = glrsr_init,
    .test_run = glrsr3_run,
    .test_cleanup = glrsr_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
