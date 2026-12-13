// wr_shared.h — C 族五件共享底盘（0203_pattern 工程）。
// 写后读回环：N 连写 → N 连读回核对（序列③"公告栏链"完整保真——
// 零命中版只有 ldp 半保丢掉了写读核对）。值 = rnd^round^slot 派生。
//
// 批 1 规格 1.4（2026-12-12）：同槽 WAW 档——burst 新增 same_slot 模式
//（env WR_WAW_SAME_SLOT=1 显式开，默认关不破坏原形态判读连续性）：
// N 连写同地址、值随 s 演进 v_s = val(rnd,round,0)^s（异值链），N 连读
// 回只验末值 v_{NW-1}；读回==v_k(k<NW-1)=更旧写覆盖末写（换序谱系，
// 报文带 k 归位）；读回==异值=值损坏。wr5/wr8/wr16 三件一改三得。
#ifndef WR_SHARED_H
#define WR_SHARED_H

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
    bool     same_slot = false;        // 批 1 同槽 WAW 档（env 开关）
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
    st->same_slot = (getenv("WR_WAW_SAME_SLOT") != nullptr);   // 批 1 档
    test->data = st;
    return EXIT_SUCCESS;
}

// N 连写→N 连读回（C 族核心序列）。写值/期望 val 派生。返回 false=坏。
// same_slot=true 时走批 1 同槽 WAW 档（见头注）。
template <int NW>
static inline bool burst(uint64_t *z, uint64_t rnd, uint64_t round, int cpu,
                         const char *id, bool same_slot = false)
{
    if (same_slot) {
        /* ---- 批 1 同槽 WAW 档：同址 N 连异值写，读回只验末值 ---- */
        uint64_t vals[NW];
        for (int s = 0; s < NW; ++s)
            vals[s] = val(rnd, round, 0) ^ (uint64_t)s;
#ifdef INJ1    /* 写序反转——换序谱系臂：读回退化为 v_0 */
        for (int s = NW - 1; s >= 0; --s)
            __asm__ volatile("str %0, [%1]" : : "r" (vals[s]), "r" (z)
                             : "memory");
#else
        for (int s = 0; s < NW; ++s)
            __asm__ volatile("str %0, [%1]" : : "r" (vals[s]), "r" (z)
                             : "memory");
#endif
#ifdef INJ2    /* 末写值污染——值损坏臂 */
        __asm__ volatile("str %0, [%1]" : : "r" (vals[NW - 1] ^ 0xA5A5A5A5A5A5A5A5ULL),
                         "r" (z) : "memory");
#endif
        /* N 连读回（序列③形状保留），只验末值 */
        uint64_t got = 0;
        for (int s = 0; s < NW; ++s)
            __asm__ volatile("ldr %0, [%1]" : "=r" (got) : "r" (z)
                             : "memory");
        if (got != vals[NW - 1]) {
            int k = -1;
            for (int s = 0; s < NW - 1; ++s)
                if (got == vals[s]) { k = s; break; }
            if (k >= 0)
                report_fail_msg(
                    "%s: same-slot WAW round %llu cpu %d got=%016llx "
                    "last-want=%016llx — STALE-k=%d: the write of v_%d "
                    "(an OLDER value) overwrote the last write — "
                    "store-buffer reorder lineage",
                    id, (unsigned long long)round, cpu,
                    (unsigned long long)got,
                    (unsigned long long)vals[NW - 1], k, k);
            else
                report_fail_msg(
                    "%s: same-slot WAW round %llu cpu %d got=%016llx "
                    "last-want=%016llx — VALUE-CORRUPTION: read-back "
                    "matches no written value",
                    id, (unsigned long long)round, cpu,
                    (unsigned long long)got,
                    (unsigned long long)vals[NW - 1]);
            return false;
        }
        return true;
    }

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
