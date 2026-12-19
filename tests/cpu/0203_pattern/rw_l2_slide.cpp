/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l2_slide — E2 族 1/5：标准 L2 滑窗（块长三档 256K/512K/1M 轮转，
// 窗 2×块，每轮随机偏移）。0203_pattern E2-1。
//
// 三配方合一：11-07 命中就发生在 L2 域滑窗（随机偏移+块长梯度保持
// L2 驻留）；写前 0x5A 污染（写丢失显形面——memcpy 金身一半）；
// 逐对即时 memcmp（11-01 转发窗秒咬）。0102 L2=512KB：256KB 档驻
// L2、1MB 档超 L2 对照。

#include "rw_slide_shared.h"

namespace { constexpr size_t E21_TIERS[] = { 256 << 10, 512 << 10, 1 << 20 };
constexpr size_t E21_MAX_BLOCK = 1 << 20; }

static int e21_init(struct test *test)
{
    return rwslide::init(test, 2 * E21_MAX_BLOCK);
}

static int e21_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rwslide::State *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;
    uint8_t *win = rwslide::win_of(test, self, 2 * E21_MAX_BLOCK);
    if (!win) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        size_t blen = E21_TIERS[rounds % 3];       // 块长梯度轮转
        size_t off = random64() % blen;            // 窗=2×块：随机滑移
        uint64_t b = rwslide::copy_fwd(win, st->src, off, blen, self,
                                       "rw_l2_slide");
        if (b) { bad += b; break; }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int e21_finish(struct test *test)
{
    return rwslide::finish(test, "rw_l2_slide");
}

DECLARE_TEST(rw_l2_slide,
             "L2-domain sliding-window copy (E2-1 of the 0203 supplement): "
             "the 11-07 hit recipe — block-size gradient 256K/512K/1M "
             "rotating per round, random offset sliding within a 2x-block "
             "window (L2-resident nondeterministic access), 0x5A "
             "pre-pollution per round exposes lost writes, immediate "
             "per-pair memcmp after each ldp/stp (ARM64)")
    .test_init = e21_init,
    .test_run = e21_run,
    .test_cleanup = e21_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
