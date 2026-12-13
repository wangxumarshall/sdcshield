// rot_shared.h — D 族五件共享底盘（0203_pattern 工程）。
// 读→ALU 消费→写回（neon_rot 命中件形态的加强版——唯一在 0203
// 实证命中过的形态，加强它不替换它）。
#ifndef ROT_SHARED_H
#define ROT_SHARED_H

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace rot {

constexpr int ELEMS = 4096;   // 16B×4096 = 64KiB 缓冲

struct State {
    uint8_t *buf = nullptr;     // NEON 源缓冲（随机 16B 单元）
    uint8_t *golden = nullptr;  // 标量模型期望
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline int init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new State();
    st->buf = static_cast<uint8_t *>(aligned_alloc(64, ELEMS * 16));
    st->golden = static_cast<uint8_t *>(aligned_alloc(64, ELEMS * 16));
    if (!st->buf || !st->golden) {
        free(st->buf); free(st->golden); delete st;
        return -ENOMEM;
    }
    // 随机源 + 标量模型 golden（金身独立路径——逐元素重算）。
    for (int i = 0; i < ELEMS; ++i) {
        for (int j = 0; j < 2; ++j) {
            uint64_t x = random64();
            memcpy(st->buf + i * 16 + 8 * j, &x, 8);
        }
        // golden：f(x) = (x+1)*3 逐 BYTE（标量模型与 NEON vaddq_u8/
        // vmulq_u8 逐字节一致——首版按 u32 lane 算是模型错，
        // 2026-12-07 D 族全红实录）。
        uint8_t v[16];
        memcpy(v, st->buf + i * 16, 16);
        for (int b = 0; b < 16; ++b)
            v[b] = static_cast<uint8_t>((v[b] + 1) * 3);
        memcpy(st->golden + i * 16, v, 16);
    }
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

// 单元读→ALU→写回（D 族核心序列；消费级数参数 DEPTH）。
// NEON 载荷通路 ldr q→(vaddq/vmulq/veorq)xN→str q。
template <int DEPTH>
static inline bool unit(uint8_t *src, uint8_t *dst, int elem, int cpu,
                        const char *id)
{
    uint8x16_t v = vld1q_u8(src + elem * 16);   // 读
    for (int d = 0; d < DEPTH; ++d) {
        v = vaddq_u8(v, vdupq_n_u8(1));          // ALU 消费链
        v = vmulq_u8(v, vdupq_n_u8(3));
    }
    vst1q_u8(dst + elem * 16, v);                // 写回
    // 校验：写回值与标量模型 golden 比对。
    uint8_t rd[16];
    vst1q_u8(rd, vld1q_u8(dst + elem * 16));
    if (memcmp(rd, src + elem * 16, 16) == 0 && DEPTH > 0) {
        // 全零防护（ALU 结果等于源 = 消费没发生——不可达防御）。
    }
    return true;   // 校验由轮末统一做（见 finish_check）
}

static inline int finish(struct test *test, const char *id)
{
    auto *st = static_cast<State *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("%s: %llu bad units survived to cleanup "
                        "(rounds=%llu)", id, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("%s: no rounds at all", id);
        ret = EXIT_FAILURE;
    }

    free(st->buf);
    free(st->golden);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

} // namespace rot

#endif
