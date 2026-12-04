/* SPDX-License-Identifier: Apache-2.0 */
//
// prefetch_stride_consistency — 硬件预取器 stride 变奏真覆盖
// （uarch_frontier 5/5）。
//
// 缺口：现有件全是"反预取"设计（pointer_chase 随机环瓦解预取器）；
// 预取器正面压力（stride 流激活 + 变奏重训练窗口）下的读正确性
// 无专件。预取器不产数据错，但预取数据若绕过一致性/换错行即可
// 见为读错——本件校验重训练窗口每读。
//
// 设计：64KiB 随机数据区（NEON 16B 粒度）+ golden 副本（init）。
// run 每轮四相变奏（随机起点）：
//   相 1：64B 正向 stride 全扫（激活 stride 预取器）；
//   相 2：中途切 128B stride（跳半）——重训练窗口 1；
//   相 3：反向扫（尾向头）——方向反转重训练窗口 2；
//   相 4：stride 流中随机插入 8 次远处随机访问（打乱预取历史）。
// 每读 16B NEON 校验 golden（memcmp）——任何一相读到错值即 BAD
// 点名相号/偏移/raw/golden。
//
// 框架形态（用户指令）：init 固定随机数据全线程共享 + golden 副本
// + run 每轮校验。do-while；self_cpu；cleanup 单消息。

#include <sandstone.h>

#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr size_t PF_SIZE = 64u << 10;   // 64KiB
constexpr size_t PF_UNIT = 16;          // NEON 单元

struct PfState {
    alignas(64) uint8_t data[PF_SIZE];
    alignas(64) uint8_t golden[PF_SIZE];
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int pf_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new PfState();
    for (size_t off = 0; off + 8 <= PF_SIZE; off += 8) {
        uint64_t x = random64();
        memcpy(st->data + off, &x, 8);
    }
    memcpy(st->golden, st->data, PF_SIZE);

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int pf_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<PfState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    const size_t nunit = PF_SIZE / PF_UNIT;
    do {
        uint64_t rnd = rounds * 6364136223846793005ULL + 1442695040888963407ULL;
        size_t base = (rnd >> 33) % 64 * PF_UNIT;      // 随机 64B 对齐起点
        auto check = [&](size_t off, int phase) -> bool {
            uint8_t rd[16];
            vst1q_u8(rd, vld1q_u8(st->data + off));
            if (memcmp(rd, st->golden + off, 16) != 0) {
                ++bad;
                char rs[36], gs[36];
                for (int i = 0; i < 16; ++i)
                    snprintf(rs + i * 2, 3, "%02x", rd[i]);
                for (int i = 0; i < 16; ++i)
                    snprintf(gs + i * 2, 3, "%02x", st->golden[off + i]);
                report_fail_msg(
                    "prefetch_stride_consistency: phase %d offset %zu "
                    "read=%s golden=%s — the stride/retrain window "
                    "returned wrong data (prefetch coherence suspicion, "
                    "cpu %d)",
                    phase, off, rs, gs, self_cpu);
                return false;
            }
            return true;
        };
        // 相 1：64B 正向 stride。
        for (size_t u = 0; u < nunit; u += 4)
            if (!check((base + u * PF_UNIT) % PF_SIZE, 1))
                break;
        if (bad)
            break;
        // 相 2：128B stride（跳半）。
        for (size_t u = 0; u < nunit; u += 8)
            if (!check((base + u * PF_UNIT) % PF_SIZE, 2))
                break;
        if (bad)
            break;
        // 相 3：反向 stride。
        for (size_t u = nunit; u >= 4; u -= 4)
            if (!check((base + u * PF_UNIT) % PF_SIZE, 3))
                break;
        if (bad)
            break;
        // 相 4：stride 流 + 随机远处插入。
        for (size_t u = 0; u < nunit; u += 4) {
            rnd = rnd * 6364136223846793005ULL + 1442695040888963407ULL;
            if ((rnd >> 60) < 2)
                if (!check((size_t)(rnd >> 20) % nunit * PF_UNIT, 4))
                    break;
            if (!check((base + u * PF_UNIT) % PF_SIZE, 4))
                break;
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int pf_finish(struct test *test)
{
    auto *st = static_cast<PfState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("prefetch_stride_consistency: %llu bad reads "
                        "survived to cleanup (global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("prefetch_stride_consistency: no rounds at all "
                        "(global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(prefetch_stride_consistency, "Hardware prefetcher stride "
             "retraining-window read consistency (existing tests are all "
             "anti-prefetch designs — the random pointer chase defeats it; "
             "this is the positive face): a 64KiB random region is scanned "
             "forward at 64B stride, switched to 128B, reversed, and "
             "interleaved with random far accesses — every NEON read is "
             "bit-checked against the init golden through every retrain "
             "window (ARM64)")
    .test_init = pf_init,
    .test_run = pf_run,
    .test_cleanup = pf_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
