// rw_slide_shared.h — E2 族（L2/L3 滑窗 + 0x5A 污染 + 即时校验）共享底盘。
// 三配方合一（11-07 L2 命中 + memcpy 金身 + 11-01 秒咬）：
// ① 随机偏移 + 块长梯度，块在 2×块宽的窗内滑移（L2 驻留域内
//    非确定访问——11-07 命中配方）；
// ② 每轮写前 0x5A 污染 dst（写丢失显形面——lazy-copy 类缺陷检出，
//    memcpy 金身配方的一半）；
// ③ 逐对 ldp→stp 后立即 memcmp 32B（11-01 转发窗秒咬配方）。
// 内存形态：共享只读 src 窗（2×max_block）+ 每 CPU 私有 dst 窗
// （懒分配——污染/拷贝跨 worker 零伪报）。
#ifndef RW_SLIDE_SHARED_H
#define RW_SLIDE_SHARED_H

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace rwslide {

struct State {
    uint8_t  *src = nullptr;     // 共享只读窗口（2×max_block，init 随机）
    uint8_t **win = nullptr;    // 每 CPU 私有污染/拷贝窗（懒分配）
    int       ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline int init(struct test *test, size_t src_sz)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new State();
    st->src = static_cast<uint8_t *>(aligned_alloc(64, src_sz));
    st->win = new uint8_t *[ncpu]();     // 零初始化——懒分配哨兵
    if (!st->src || !st->win) {
        free(st->src); delete[] st->win; delete st;
        return -ENOMEM;
    }
    for (size_t o = 0; o + 8 <= src_sz; o += 8) {
        uint64_t x = random64();
        memcpy(st->src + o, &x, 8);
    }
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

// 每 CPU 窗口懒分配（首次 run 分配，finish 统一释放）。
static inline uint8_t *win_of(struct test *test, int self, size_t win_sz)
{
    auto *st = static_cast<State *>(test->data);
    if (self < 0 || self >= st->ncpu)
        return nullptr;
    if (!st->win[self])
        st->win[self] = static_cast<uint8_t *>(aligned_alloc(64, win_sz));
    return st->win[self];
}

// 正向滑窗拷贝轮：污染 0x5A → 逐对 ldp/stp → 逐对即时 memcmp。
// 坏值在污染残留（0x5A≠src）或拷贝损坏处当场点名。
static inline uint64_t copy_fwd(uint8_t *win, const uint8_t *src,
                                size_t off, size_t blen, int self,
                                const char *id)
{
    uint8_t *dst = win + off;
    const uint8_t *s = src + off;
    memset(dst, 0x5A, blen);              // 每轮写前污染（写丢失显形面）
    uint64_t bad = 0;
    for (size_t o = 0; o + 32 <= blen; o += 32) {
        uint8x16_t v0, v1;
        __asm__ volatile(
            "ldp %q0, %q1, [%2]"
            : "=w" (v0), "=w" (v1)
            : "r" (s + o)
            : "memory");
        __asm__ volatile(
            "stp %q0, %q1, [%2]"
            :
            : "w" (v0), "w" (v1), "r" (dst + o)
            : "memory");
        if (memcmp(dst + o, s + o, 32) != 0) {
            ++bad;
            report_fail_msg(
                "%s: pair %zu off %zu blen %zu — slid-window copy "
                "corrupted data (cpu %d)", id, o, off, blen, self);
            break;
        }
    }
    return bad;
}

// 反向滑窗拷贝轮（pingpong 反轮）：对序递减（地址降序——对内
// ldp→stp 仍相邻）。
static inline uint64_t copy_bwd(uint8_t *win, const uint8_t *src,
                                size_t off, size_t blen, int self,
                                const char *id)
{
    uint8_t *dst = win + off;
    const uint8_t *s = src + off;
    memset(dst, 0x5A, blen);
    uint64_t bad = 0;
    for (size_t o = blen - 32; ; o -= 32) {
        uint8x16_t v0, v1;
        __asm__ volatile(
            "ldp %q0, %q1, [%2]"
            : "=w" (v0), "=w" (v1)
            : "r" (s + o)
            : "memory");
        __asm__ volatile(
            "stp %q0, %q1, [%2]"
            :
            : "w" (v0), "w" (v1), "r" (dst + o)
            : "memory");
        if (memcmp(dst + o, s + o, 32) != 0) {
            ++bad;
            report_fail_msg(
                "%s: pair %zu (bwd) off %zu blen %zu — slid-window copy "
                "corrupted data (cpu %d)", id, o, off, blen, self);
            break;
        }
        if (o == 0)
            break;
    }
    return bad;
}

// ALU 消费轮（流量+消费+滑窗三合一——两命中件配方并联）：
// 读→vaddq/vmulq 消费→写回，逐对即时对标量模型（模型先算、窗外）。
static inline uint64_t copy_alu(uint8_t *win, const uint8_t *src,
                                size_t off, size_t blen, int self,
                                const char *id)
{
    uint8_t *dst = win + off;
    const uint8_t *s = src + off;
    memset(dst, 0x5A, blen);
    uint64_t bad = 0;
    for (size_t o = 0; o + 32 <= blen; o += 32) {
        // 标量模型先算（金身独立路径；挪出写→读窗）。
        uint8_t w[32];
        memcpy(w, s + o, 32);
        for (int b = 0; b < 32; ++b)
            w[b] = static_cast<uint8_t>((w[b] + 1) * 3);
        uint8x16_t v0, v1;
        __asm__ volatile(
            "ldp %q0, %q1, [%2]"
            : "=w" (v0), "=w" (v1)
            : "r" (s + o)
            : "memory");
        v0 = vaddq_u8(v0, vdupq_n_u8(1));   // ALU 消费链
        v1 = vaddq_u8(v1, vdupq_n_u8(1));
        v0 = vmulq_u8(v0, vdupq_n_u8(3));
        v1 = vmulq_u8(v1, vdupq_n_u8(3));
        __asm__ volatile(
            "stp %q0, %q1, [%2]"
            :
            : "w" (v0), "w" (v1), "r" (dst + o)
            : "memory");
        if (memcmp(dst + o, w, 32) != 0) {
            ++bad;
            report_fail_msg(
                "%s: pair %zu (alu) off %zu blen %zu dst != scalar model "
                "— consumed slid-window copy corrupted (cpu %d)",
                id, o, off, blen, self);
            break;
        }
    }
    return bad;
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
        report_fail_msg("%s: %llu bad pairs survived (rounds=%llu)",
                        id, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("%s: no rounds at all", id);
        ret = EXIT_FAILURE;
    }
    free(st->src);
    for (int c = 0; c < st->ncpu; ++c)
        free(st->win[c]);
    delete[] st->win;
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

} // namespace rwslide

#endif
