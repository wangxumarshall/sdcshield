/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l3_slide — E2 族 5/5：超 L2 对照滑窗（块长 1M/4M 轮转——L3/DRAM
// 域滑窗，与 L2 族做检测域差分）。0203_pattern E2-5。
//
// 与 E2-1 同底盘（滑窗+0x5A 污染+逐对即时比对），差异仅块长升档：
// 窗=2×块，私有窗 8MB/CPU（部署提示：全核时每 worker 8MB 私有窗 +
// 8MB 共享 src）。

#include "rw_slide_shared.h"

namespace { constexpr size_t E25_TIERS[] = { 1 << 20, 4 << 20 };
constexpr size_t E25_MAX_BLOCK = 4 << 20; }

static int e25_init(struct test *test)
{
    return rwslide::init(test, 2 * E25_MAX_BLOCK);
}

static int e25_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rwslide::State *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;
    uint8_t *win = rwslide::win_of(test, self, 2 * E25_MAX_BLOCK);
    if (!win) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        size_t blen = E25_TIERS[rounds % 2];       // 1M/4M 域差分梯度
        size_t off = random64() % blen;
        uint64_t b = rwslide::copy_fwd(win, st->src, off, blen, self,
                                       "rw_l3_slide");
        if (b) { bad += b; break; }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int e25_finish(struct test *test)
{
    return rwslide::finish(test, "rw_l3_slide");
}

DECLARE_TEST(rw_l3_slide,
             "Beyond-L2 contrast sliding-window copy (E2-5 of the 0203 "
             "supplement): same chassis as E2-1 but block sizes jump to "
             "1M/4M — the window slides in the L3/DRAM domain, giving a "
             "detection-domain differential against the L2 family "
             "(ARM64)")
    .test_init = e25_init,
    .test_run = e25_run,
    .test_cleanup = e25_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
