/* SPDX-License-Identifier: Apache-2.0 */
//
// rot_consume_wb_waw{,_d1,_d3} — 同址 WAW 写侧判别臂（0203 批 1
// 规格 1.3，rot_consume_wb_dual 的 Q→P 同址变体，三档距离）。
//
// 画像依据（0102 CPU179 store 数据寄存器独立谱系先例——load 在途段
// 的写侧对偶）：现有 84 件多写全为不同目的地，无一件同址多写；分档
// 异值写才能判"末写是否真赢"（同值写的序损坏不可见）。
//
// 形态：每单元 同址两条 str q——v_first 与 v_last 异值
//（v_first = golden^round 字节序，v_last = v_first^0xA5），两写间隔
// 三档：d0 零距（背靠背）/ d1 夹 1 条 veorq ALU / d3 夹 8 连房钉
// ldr q 装载洪流；末读回验 v_last。
// 归因三向：got==v_first → 末写没赢=WAW 换序实锤（store buffer 保序
// 谱系）；got==异值 → 值损坏；报文 first/last/got 全 16B 十六进制。
// 原 rot_consume_wb_dual 保留为不同址对照臂（判读阶梯：同址红+不同
// 址绿=store buffer 保序坐实）。
//
// 房钉纪律（D 族惯例）：单指令 asm volatile 形式（str %q0,[%1] /
// ldr %q0,[%1]），寄存器编译器分配，零字面寄存器号。NEON 货
// uint8x16_t 照旧。随机数据 random64（框架 RNG）。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。

#include "rot_shared.h"

#if !defined(__aarch64__)
static int waw_skip(struct test *test) { log_skip("aarch64-only (0203_pattern WAW series)"); return EXIT_SKIP; }
#define WAW_DECLARE(id, tier_desc) \
DECLARE_TEST(id, "same-address WAW store discriminator, " tier_desc) \
    .test_init = waw_skip, .test_run = waw_skip, .test_cleanup = waw_skip, \
    .quality_level = TEST_QUALITY_BETA, \
END_DECLARE_TEST
WAW_DECLARE(rot_consume_wb_waw, "d0 zero-distance tier")
WAW_DECLARE(rot_consume_wb_waw_d1, "d1 one-ALU interpose tier")
WAW_DECLARE(rot_consume_wb_waw_d3, "d3 load-flood interpose tier")
#else /* __aarch64__ */

namespace {
/* house pins: single-instruction forms, registers free */
static inline void store_q(void *addr, uint8x16_t v) {
    __asm__ volatile ("str %q0, [%1]" :: "w"(v), "r"(addr) : "memory");
}
static inline uint8x16_t load_q(const void *addr) {
    uint8x16_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}
} // namespace

/* one WAW unit: two same-address stores of DISTINCT values with the
 * DIST-tiered interpose, read back, verified against the LAST value. */
template <int DIST>
static inline bool waw_unit(uint8_t *P, uint8_t *src, int i, uint64_t round,
                            int cpu, const char *id)
{
    /* value evolution: v_first = golden ^ round (byte-wise), v_last =
     * v_first ^ 0xA5 — distinct values so a reorder is VISIBLE. */
    const uint8_t rb = (uint8_t)(round & 0xFF);
    uint8_t vf[16], vl[16];
    for (int b = 0; b < 16; ++b) {
        vf[b] = (uint8_t)(src[i * 16 + b] ^ rb);
        vl[b] = (uint8_t)(vf[b] ^ 0xA5);
    }
    const uint8x16_t v_first = veorq_u8(vld1q_u8(src + i * 16), vdupq_n_u8(rb));
    const uint8x16_t v_last  = veorq_u8(v_first, vdupq_n_u8(0xA5));

    /* store #1 (the same address as store #2 — the WAW pair) */
    store_q(P + i * 16, v_first);

    /* the interpose — three tiers of distance between the same-address
     * stores: d0 = nothing (back-to-back), d1 = one veorq ALU, d3 = an
     * 8-deep pinned load flood over the read-only source region. */
    if (DIST == 1) {
        const uint8x16_t f = veorq_u8(v_first, vdupq_n_u8(0x3C));
        (void)f;
    } else if (DIST == 3) {
        uint8x16_t fl[8];
        for (int k = 0; k < 8; ++k)
            fl[k] = load_q(src + ((i + k * 67) & (rot::ELEMS - 1)) * 16);
        (void)fl;
    }

    /* store #2 — the LAST write must win (INJ1 skips it: the read-back
     * then returns v_first = the WAW-reorder signature) */
#ifndef INJ1
    store_q(P + i * 16, v_last);
#endif
#ifdef INJ2    /* the last store's VALUE corrupted — the value-damage arm */
    {
        uint8x16_t bad = veorq_u8(v_last, vdupq_n_u8(0x0F));
        store_q(P + i * 16, bad);
    }
#endif

    /* read back and verify the LAST value */
    const uint8x16_t gotv = load_q(P + i * 16);
    uint8_t got[16];
    vst1q_u8(got, gotv);
    if (memcmp(got, vl, 16) != 0) {
        /* attribution: got==v_first → the last write did not win (WAW
         * reorder, the 0102 store-buffer-ordering lineage); anything
         * else → the value itself was damaged. */
        const bool reorder = memcmp(got, vf, 16) == 0;
        uint64_t g0, g1, f0, f1, l0, l1;
        memcpy(&g0, got, 8);      memcpy(&g1, got + 8, 8);
        memcpy(&f0, vf, 8);       memcpy(&f1, vf + 8, 8);
        memcpy(&l0, vl, 8);       memcpy(&l1, vl + 8, 8);
        report_fail_msg("%s: WAW unit %d miscompare round=%llu cpu=%d "
                        "got=0x%016lx%016lx first=0x%016lx%016lx "
                        "last=0x%016lx%016lx — %s",
                        id, i, (unsigned long long)round, cpu,
                        (unsigned long)g1, (unsigned long)g0,
                        (unsigned long)f1, (unsigned long)f0,
                        (unsigned long)l1, (unsigned long)l0,
                        reorder ? "WAW-REORDER: read-back matches the FIRST "
                                  "value — the last same-address store did "
                                  "not win (store-buffer ordering lineage)"
                                : "VALUE-CORRUPTION: read-back matches "
                                  "neither value — the store data path "
                                  "was damaged");
        return false;
    }
    return true;
}

template <int DIST>
static int waw_run(struct test *test, int cpu)
{
    auto *st = static_cast<rot::State *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint8_t *P = st->buf;    /* the WAW write region (same address pair) */
    uint64_t rounds = 0, bad = 0;
    do {
        for (int i = self_cpu; i < rot::ELEMS; i += st->ncpu) {
            if (!waw_unit<DIST>(P, st->golden, i, rounds, self_cpu, test->id)) {
                ++bad;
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

static int waw_d0_run(struct test *t, int c) { return waw_run<0>(t, c); }
static int waw_d1_run(struct test *t, int c) { return waw_run<1>(t, c); }
static int waw_d3_run(struct test *t, int c) { return waw_run<3>(t, c); }
static int waw_d0_finish(struct test *t) { return rot::finish(t, "rot_consume_wb_waw"); }
static int waw_d1_finish(struct test *t) { return rot::finish(t, "rot_consume_wb_waw_d1"); }
static int waw_d3_finish(struct test *t) { return rot::finish(t, "rot_consume_wb_waw_d3"); }

/* NOTE: DECLARE_TEST must stay LITERAL (line-anchored) — the short-id
 * generator's regex does not expand helper macros. */
DECLARE_TEST(rot_consume_wb_waw, "same-address WAW store discriminator (0203 batch-1 write-side arm, d0 zero-distance): two str q stores to the SAME address carrying DISTINCT values (v_first = golden^round byte-wise, v_last = v_first^0xA5) back-to-back with no interpose, then a pinned read-back verified against the LAST value — got==first = WAW reorder (the store-buffer ordering lineage, 0102's store-side dual of the load-return lesion), got==neither = value corruption; fail message carries first/last/got as full 16-byte hex; the original rot_consume_wb_dual stays the different-address control arm; house pins (single str q / ldr q asm forms, compiler-allocated registers), NEON uint8x16_t data, framework RNG")
    .test_init = rot::init,
    .test_run = waw_d0_run,
    .test_cleanup = waw_d0_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(rot_consume_wb_waw_d1, "same-address WAW store discriminator (0203 batch-1 write-side arm, d1 one-ALU interpose): two str q stores to the SAME address carrying DISTINCT values (v_first = golden^round byte-wise, v_last = v_first^0xA5) with one veorq ALU interposed between them, then a pinned read-back verified against the LAST value — got==first = WAW reorder (store-buffer ordering lineage), got==neither = value corruption; fail message carries first/last/got as full 16-byte hex; original rot_consume_wb_dual stays the different-address control arm; house pins, NEON uint8x16_t data, framework RNG")
    .test_init = rot::init,
    .test_run = waw_d1_run,
    .test_cleanup = waw_d1_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(rot_consume_wb_waw_d3, "same-address WAW store discriminator (0203 batch-1 write-side arm, d3 load-flood interpose): two str q stores to the SAME address carrying DISTINCT values (v_first = golden^round byte-wise, v_last = v_first^0xA5) with an 8-deep pinned ldr q load flood interposed between them (the deferred-distance tier), then a pinned read-back verified against the LAST value — got==first = WAW reorder (store-buffer ordering lineage), got==neither = value corruption; fail message carries first/last/got as full 16-byte hex; original rot_consume_wb_dual stays the different-address control arm; house pins, NEON uint8x16_t data, framework RNG")
    .test_init = rot::init,
    .test_run = waw_d3_run,
    .test_cleanup = waw_d3_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
