/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l2_slide_rnd — E2 族 2/5：随机块长滑窗（每轮块长随机 128K..1M、
// 128K 步进——消除固定块探测偏差）。0203_pattern E2-2。
//
// 与 E2-1 同底盘（滑窗+0x5A 污染+逐对即时比对），差异仅块长策略。

#include "rw_slide_shared.h"

namespace { constexpr size_t E22_MAX_BLOCK = 1 << 20;
constexpr size_t E22_STEP = 128 << 10; }

static int e22_init(struct test *test)
{
    return rwslide::init(test, 2 * E22_MAX_BLOCK);
}

static int e22_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<rwslide::State *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;
    uint8_t *win = rwslide::win_of(test, self, 2 * E22_MAX_BLOCK);
    if (!win) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 随机块长：128K..1M、128K 步进（8 档等概率）。
        size_t blen = E22_STEP * (1 + random64() % 8);
        size_t off = random64() % blen;
        uint64_t b = rwslide::copy_fwd(win, st->src, off, blen, self,
                                       "rw_l2_slide_rnd");
        if (b) { bad += b; break; }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad_cnt[self] += bad;
    return EXIT_SUCCESS;
}

static int e22_finish(struct test *test)
{
    return rwslide::finish(test, "rw_l2_slide_rnd");
}

DECLARE_TEST(rw_l2_slide_rnd,
             "Random block-size sliding-window copy (E2-2 of the 0203 "
             "supplement): same slid-window + 0x5A pollution + immediate "
             "per-pair memcmp chassis as E2-1 but the block length is "
             "randomized per round 128K..1M in 128K steps — eliminating "
             "fixed-block probing bias (ARM64)")
    .test_init = e22_init,
    .test_run = e22_run,
    .test_cleanup = e22_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
