/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l2_slide_pingpong — E2 族 3/5：往返滑窗（正轮对序递增、反轮对序
// 递减——地址方向交替触发）。0203_pattern E2-3。
//
// 与 E2-1 同底盘（滑窗+0x5A 污染+逐对即时比对），差异仅方向交替：
// 偶轮正向 copy_fwd、奇轮反向 copy_bwd（对内 ldp→stp 仍相邻）。

#include "rw_slide_shared.h"

namespace { constexpr size_t E23_TIERS[] = { 256 << 10, 512 << 10, 1 << 20 };
constexpr size_t E23_MAX_BLOCK = 1 << 20; }

static int e23_init(struct test *test)
{
    return rwslide::init(test, 2 * E23_MAX_BLOCK);
}

static int e23_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rwslide::State *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;
    uint8_t *win = rwslide::win_of(test, self, 2 * E23_MAX_BLOCK);
    if (!win) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        size_t blen = E23_TIERS[rounds % 3];
        size_t off = random64() % blen;
        uint64_t b = (rounds & 1)
            ? rwslide::copy_bwd(win, st->src, off, blen, self,
                                "rw_l2_slide_pingpong")
            : rwslide::copy_fwd(win, st->src, off, blen, self,
                                "rw_l2_slide_pingpong");
        if (b) { bad += b; break; }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int e23_finish(struct test *test)
{
    return rwslide::finish(test, "rw_l2_slide_pingpong");
}

DECLARE_TEST(rw_l2_slide_pingpong,
             "Ping-pong sliding-window copy (E2-3 of the 0203 supplement): "
             "same chassis as E2-1 but the copy direction alternates per "
             "round — even rounds ascend, odd rounds descend (pair order "
             "reversed; each pair's ldp->stp stays adjacent) — forward/"
             "backward address-direction alternation on the L2 slid "
             "window (ARM64)")
    .test_init = e23_init,
    .test_run = e23_run,
    .test_cleanup = e23_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
