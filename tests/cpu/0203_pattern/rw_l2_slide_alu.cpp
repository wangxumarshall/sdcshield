/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l2_slide_alu — E2 族 4/5：滑窗+ALU 消费（流量+消费+滑窗三合一
// ——两命中件配方并联）。0203_pattern E2-4。
//
// 与 E2-1 同底盘，差异：拷贝对升级为 读→vaddq/vmulq 消费→写回，
// 逐对即时对标量模型（模型先算、窗外）。0x5A 污染面不变——丢写
// 显形 + 消费值错当场点名。

#include "rw_slide_shared.h"

namespace { constexpr size_t E24_TIERS[] = { 256 << 10, 512 << 10, 1 << 20 };
constexpr size_t E24_MAX_BLOCK = 1 << 20; }

static int e24_init(struct test *test)
{
    return rwslide::init(test, 2 * E24_MAX_BLOCK);
}

static int e24_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rwslide::State *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;
    uint8_t *win = rwslide::win_of(test, self, 2 * E24_MAX_BLOCK);
    if (!win) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        size_t blen = E24_TIERS[rounds % 3];
        size_t off = random64() % blen;
        uint64_t b = rwslide::copy_alu(win, st->src, off, blen, self,
                                       "rw_l2_slide_alu");
        if (b) { bad += b; break; }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int e24_finish(struct test *test)
{
    return rwslide::finish(test, "rw_l2_slide_alu");
}

DECLARE_TEST(rw_l2_slide_alu,
             "ALU-consumed sliding-window copy (E2-4 of the 0203 "
             "supplement): traffic + consumption + slide in one — each "
             "pair is read, passed through vaddq/vmulq consumption, "
             "written back and immediately compared against the scalar "
             "model; the two hit-test recipes grafted onto the 11-07 "
             "slid window (ARM64)")
    .test_init = e24_init,
    .test_run = e24_run,
    .test_cleanup = e24_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
