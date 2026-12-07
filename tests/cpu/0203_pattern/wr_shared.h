// wr_shared.h — C 族五件共享底盘（0203_pattern 工程）。
// 写后读回环：N 连写 → N 连读回核对（序列③"公告栏链"完整保真——
// 零命中版只有 ldp 半保丢掉了写读核对）。值 = rnd^round^slot 派生。
#ifndef WR_SHARED_H
#define WR_SHARED_H

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace wr {

constexpr int ZONE = 1024;   // 8B×1024 = 8KiB 公告栏（per-worker 分片）

struct State {
    uint64_t *zone = nullptr;          // ncpu × ZONE（per-worker 分片，
                                       // 单核模式写读自洽无竞争）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline uint64_t val(uint64_t rnd, uint64_t round, int slot)
{
    return rnd ^ (round * 0x9E3779B97F4A7C15ULL) ^ (uint64_t)slot;
}

static inline int init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new State();
    st->zone = static_cast<uint64_t *>(aligned_alloc(64,
        sizeof(uint64_t) * ZONE * static_cast<size_t>(ncpu)));
    if (!st->zone) {
        delete st;
        return -ENOMEM;
    }
    for (size_t i = 0; i < static_cast<size_t>(ZONE) * ncpu; ++i)
        st->zone[i] = 0;
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

// N 连写→N 连读回（C 族核心序列）。写值/期望 val 派生。返回 false=坏。
template <int NW>
static inline bool burst(uint64_t *z, uint64_t rnd, uint64_t round, int cpu,
                         const char *id)
{
    // 写阶段：N 连写（asm 钉死写序——背靠背 str）。
    uint64_t vals[NW];
    for (int s = 0; s < NW; ++s)
        vals[s] = val(rnd, round, s);
    for (int s = 0; s < NW; ++s)
        __asm__ volatile("str %0, [%1]" : : "r" (vals[s]), "r" (z + s)
                         : "memory");
    // 读阶段：N 连读回核对。
    for (int s = 0; s < NW; ++s) {
        uint64_t got;
        __asm__ volatile("ldr %0, [%1]" : "=r" (got) : "r" (z + s)
                         : "memory");
        if (got != vals[s]) {
            report_fail_msg(
                "%s: slot %d round %llu wrote %016llx read back %016llx "
                "— store vanished or wrong in the write-then-reload ring "
                "(cpu %d)",
                id, s, (unsigned long long)round,
                (unsigned long long)vals[s], (unsigned long long)got, cpu);
            return false;
        }
    }
    return true;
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
        report_fail_msg("%s: %llu bad slots survived to cleanup "
                        "(rounds=%llu)", id, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("%s: no rounds at all", id);
        ret = EXIT_FAILURE;
    }

    free(st->zone);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

} // namespace wr

#endif
