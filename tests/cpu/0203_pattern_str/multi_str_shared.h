// multi_str_shared.h — 批 3 多次 str 多样性谱系共享底盘（2026-12-13，
// 0203 出规格 §3：以 gpr_multi_str 为母体逐件换一轴）。
//
// 母体四归因链 + 全部判别纪律逐字继承（判读工具链不换——报文格式
// 与 gpr_multi_str 逐字段兼容）：
//   ① 仅 1/N 路错 → SINGLE-STR（单条 str 在途数据损坏，store 路签名）；
//   ② N 路"同值"全错 → PRE-STORE-BAD（写前已坏，装载/源侧签名；
//      异值版判据=每路各自错——报文逐路出）；
//   ③ 错值=0x5A5A.. → LOST-WRITE（该 str 整条丢失）；
//   ④ 复读全对而首读错 → DETECTOR-GHOST（检测器自身 ldp 在途）。
//
// 批 3 共同硬性条款（§3.x，全批适用）：
//   - 间隔洪流工作集 ≥256KB（4KB 级形不成 store buffer 挤压——
//     2026-12-13 实测欠账钉死）：MS_FLOOD_ELEMS = 1<<16 (512KB)；
//   - fail 报文行内嵌当轮 seed（random_format_seed()，BETA 单行条目
//     无 state 的 -s 重放锚点缺口闭环）；
//   - 金身基准=快照（非写时 live 值——单边注入铁律，第五犯后立规）；
//   - 0x5A 预污染（丢写显形面）。
#ifndef MULTI_STR_SHARED_H
#define MULTI_STR_SHARED_H

#include <sandstone.h>
#include "sandstone_p.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <string>
#include <vector>
#include <unistd.h>

namespace msx {

constexpr size_t SRC_ELEMS     = 1 << 17;   /* 512KB source (L2-edge) */
constexpr size_t FLOOD_ELEMS   = 1 << 16;   /* 512KB flood window (>=256KB clause) */
constexpr int     LOOP_N       = 16;        /* TEST_LOOP cycles — N is CYCLES */
constexpr uint64_t POISON      = 0x5A5A5A5A5A5A5A5Aull;
constexpr int     MAX_CPUS_GUESS = 256;

struct Data {
    uint64_t *src;            /* random source (framework RNG) */
    uint64_t *src_golden;     /* snapshot — the comparison baseline */
    uint64_t *flood;          /* interpose-flood buffer (read storm target) */
    uint64_t *zone;           /* per-worker target storage, groups of N */
    size_t    zone_groups;    /* groups per worker */
    size_t    group_elems;    /* elements per group (= N paths) */
    int       ncpu;
};

static inline int init(struct test *test, size_t zone_groups, size_t group_elems)
{
    auto *d = static_cast<Data *>(calloc(1, sizeof(Data)));
    if (!d)
        return EXIT_FAILURE;
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        ncpu_l = 1;
    d->ncpu = (int)ncpu_l;
    d->zone_groups = zone_groups;
    d->group_elems = group_elems;

    d->src = static_cast<uint64_t *>(aligned_alloc(64, SRC_ELEMS * sizeof(uint64_t)));
    d->src_golden = static_cast<uint64_t *>(aligned_alloc(64, SRC_ELEMS * sizeof(uint64_t)));
    d->flood = static_cast<uint64_t *>(aligned_alloc(64, FLOOD_ELEMS * sizeof(uint64_t)));
    d->zone = static_cast<uint64_t *>(aligned_alloc(64,
                    zone_groups * group_elems * MAX_CPUS_GUESS * sizeof(uint64_t)));
    if (!d->src || !d->src_golden || !d->flood || !d->zone) {
        free(d->src); free(d->src_golden); free(d->flood); free(d->zone); free(d);
        return EXIT_FAILURE;
    }
    memset_random(d->src, SRC_ELEMS * sizeof(uint64_t));
    memcpy(d->src_golden, d->src, SRC_ELEMS * sizeof(uint64_t));
    memset_random(d->flood, FLOOD_ELEMS * sizeof(uint64_t));
    memset(d->zone, 0, zone_groups * group_elems * MAX_CPUS_GUESS * sizeof(uint64_t));
    test->data = d;
    return EXIT_SUCCESS;
}

static inline int finish(struct test *test)
{
    auto *d = static_cast<Data *>(test->data);
    if (d) {
        free(d->src); free(d->src_golden); free(d->flood); free(d->zone); free(d);
    }
    return EXIT_SUCCESS;
}

/* the >=256KB interposed READ flood (batch-3 §3.x hard clause): 8-slot
 * accumulator storm over the flood buffer — the deferred body. */
static inline void read_flood(const uint64_t *p)
{
    uint64_t s[8] = {0, 0, 0, 0, 0, 0, 0, 0};
#pragma GCC unroll 8
    for (size_t i = 0; i + 8 <= FLOOD_ELEMS; i += 8) {
        s[0] += p[i + 0]; s[1] += p[i + 1]; s[2] += p[i + 2]; s[3] += p[i + 3];
        s[4] += p[i + 4]; s[5] += p[i + 5]; s[6] += p[i + 6]; s[7] += p[i + 7];
    }
    (void)s;
}

/* per-worker zone base: stride = zone_groups * group_elems elements
 * (the v1 bug was striding by zone_groups alone — N=5 workers overlapped
 * into each other's groups → heap corruption, caught by RED as
 * free(): invalid next size) */
static inline uint64_t *zone_of(Data *d, int self)
{
    return d->zone + (size_t)self * d->zone_groups * d->group_elems;
}
static inline size_t group_of(uint64_t round, int self)
{
    /* group advances per round within the worker's OWN zone slice
     * (zone_of already strides by self — no cross-worker term needed;
     * the v2/v3 all-core race came from worker-pair collision deltas in
     * the *7919 mixer, not from sharing).  Plain round modulo: a group
     * is reused after zone_groups(1024) rounds — beyond every defer
     * window (defer_long 64 / rls 16), so pending records never see
     * their slots rewritten before verification. */
    (void)self;
    return (size_t)(round % 1024u);
}

/* fail-time four-way attribution, one packed message (first-call-aborts
 * rule), format field-compatible with gpr_multi_str: paths-now /
 * shadow-first-read / want / verdict / seed.  `reread` = fresh re-read
 * of every path at fail time. */
static inline void report_four(struct test *test, uint64_t round, int cpu,
                               const uint64_t *z, size_t base, int N,
                               const uint64_t *want,   /* per-path golden */
                               const uint64_t *shadow, /* first reads */
                               const char *extra)
{
    uint64_t reread[8];
    int wrong_now = 0, poison_now = 0;
    for (int k = 0; k < N; ++k) {
        reread[k] = z[base + k];
        if (reread[k] != want[k]) ++wrong_now;
        if (reread[k] == POISON) ++poison_now;
    }
    const bool ghost = (wrong_now == 0);
    const bool lost = (poison_now > 0);
    const bool single = (wrong_now == 1 && !lost);

    char paths[8 * 32];  paths[0] = '\0';
    char shadow_s[8 * 32]; shadow_s[0] = '\0';
    char want_s[8 * 32];  want_s[0] = '\0';
    for (int k = 0; k < N; ++k) {
        char one[32];
        snprintf(one, sizeof(one), "%s0x%016lx", k ? "," : "", (unsigned long)reread[k]);
        strncat(paths, one, sizeof(paths) - strlen(paths) - 1);
        snprintf(one, sizeof(one), "%s0x%016lx", k ? "," : "", (unsigned long)shadow[k]);
        strncat(shadow_s, one, sizeof(shadow_s) - strlen(shadow_s) - 1);
        snprintf(one, sizeof(one), "%s0x%016lx", k ? "," : "", (unsigned long)want[k]);
        strncat(want_s, one, sizeof(want_s) - strlen(want_s) - 1);
    }
    const char *verdict;
    if (ghost)       verdict = "DETECTOR-GHOST: re-read all correct — the detector's own first ldp was bitten in flight (hit2 signature)";
    else if (lost)   verdict = "LOST-WRITE: target still 0x5A — the str vanished entirely";
    else if (single) verdict = "SINGLE-STR: exactly one path wrong — in-flight str data corruption (store-path signature)";
    else             verdict = "MULTI-WRONG: multiple paths wrong — see per-path values (distinct-value batteries attribute per path)";

    const std::string seed_s = random_format_seed();
    report_fail_msg("%s: multi-str deferred-final miscompare round=%lu cpu=%d "
                    "paths-now=[%s] shadow-first-read=[%s] want=[%s]%s%s "
                    "— %s seed=%s",
                    test->id, (unsigned long)round, cpu,
                    paths, shadow_s, want_s,
                    extra ? " " : "", extra ? extra : "",
                    verdict, seed_s.c_str());
}

} // namespace msx

#endif
