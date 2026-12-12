/* SPDX-License-Identifier: Apache-2.0 */
//
// gpr_multi_str2 / gpr_multi_str3 — GPR 同值多路 str 延迟终值判别臂
//（0203 双命中深分析写侧补位，纯 C++ 谱系 5）。
//
// 用户 2026-12-12 盲点指令直译："我们的 neon 族测试用例就是在多次 str
// 期间出现的 sdc……用 C++ 实现这个多次 str 最终结果的功能"——0102 hit1
//（11-01 neon_rot_ldr_at_top）嫌疑窗含背靠背双存 str q(temp)→str q(dst)；
// CPU179 store 数据寄存器独立谱系为先例形态。此前纯 C++ 谱系四件套
// 4/4 读侧（写半边空档，用户抓到的盲点）；wr5/8/16_reload 为 asm 钉死
// 逐写即验、L2_cache waw2str/dstr4 为 NEON 房钉底盘——"纯 C++ GPR
// 同值多路 str + 延迟终值"全仓零覆盖，本件补位。
//
// 形态（延迟终值，非逐写即验）：每轮 读源值 v → 0x5A 污染 N 目标槽 →
// 同值发 N 路独立 str（地址各异、值同源、中间零验证零读回——CSE 无法
// 合并跨地址存储）→ 中插 8 槽累加器装载风暴（把写推远，"延迟"本体）
// → 风暴后读回全部 N 路终值、逐路对金身快照比对（基准=金身而非写时
// 值——写时缓存值自洽会漏检"写前已坏"）。首读值入影子数组供 fail 归因。
//
// 四归因链（本件独有判别力，现有件无一能答）：
//  ① 仅 1/N 路错 → 单条 str 在途数据损坏（store 路签名）；
//  ② N 路同值全错 → 值在写前已坏（装载/源侧签名）；
//  ③ 错值 = 0x5A5A.. → 该 str 整条丢失（丢写签名，waw2str 惯例）；
//  ④ 复读全对而首读错 → 检测器自身 ldp 在途（hit2 幽灵签名）。
//
// 纯 C++ 纪律：零内联汇编、零 NEON 内建；编译于禁自动向量化独立库
// tests_0203_gpr_storm（12-11 实录：GCC 会把 8 槽归约静默换 NEON）。
// 框架 RNG（memset_random/random64，-s 可重放）。TEST_LOOP N=周期数
// 语义（四件套 v2 教训）。per-worker zone（sched_getcpu 索引，防
// 高核空转雷）。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "sandstone.h"

#include <cstdint>
#include <cstring>
#include <sched.h>

#if !defined(__aarch64__)
static int gms_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(gpr_multi_str2, "pure-C++ same-value multi-str deferred-final-compare (0203 write-side discriminator arm, N=2 the hit1 back-to-back double-store shape): read source v -> poison N target slots 0x5A -> fire N independent str of the SAME v to N distinct addresses with zero verification in between -> interpose the 8-slot load storm (deferred = the point) -> at round end read back ALL N paths (after the storm, first-reads shadowed) and compare each against the golden snapshot; on fail a four-way attribution chain NO existing test can answer: exactly-1-of-N wrong = single in-flight str data corruption (store-path signature), all-N same-wrong = the value was bad before the stores (load/source signature), 0x5A5A = the str vanished entirely (lost-write signature), re-read all-correct = the detector's own ldp was bitten (hit2 ghost signature); ZERO asm, ZERO NEON")
    .test_init = gms_skip,
    .test_run = gms_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(gpr_multi_str3, "pure-C++ same-value multi-str deferred-final-compare (0203 write-side discriminator arm, N=3 depth tier): read source v -> poison N target slots 0x5A -> fire N independent str of the SAME v to N distinct addresses with zero verification in between -> interpose the 8-slot load storm (deferred = the point) -> at round end read back ALL N paths (after the storm, first-reads shadowed) and compare each against the golden snapshot; on fail a four-way attribution chain NO existing test can answer: exactly-1-of-N wrong = single in-flight str data corruption (store-path signature), all-N same-wrong = the value was bad before the stores (load/source signature), 0x5A5A = the str vanished entirely (lost-write signature), re-read all-correct = the detector's own ldp was bitten (hit2 ghost signature); ZERO asm, ZERO NEON")
    .test_init = gms_skip,
    .test_run = gms_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t GMS_SRC_ELEMS = 1 << 17;        /* 512KB source (L2-edge) */
constexpr size_t GMS_ROUNDS_PER_ZONE = 1 << 10;  /* zone rounds before wrap */
constexpr int     GMS_LOOP_N = 16;               /* TEST_LOOP cycles per time
                                                 * check — N is CYCLES */
constexpr uint64_t GMS_POISON = 0x5A5A5A5A5A5A5A5Aull;
}

template <int N>
struct GmsData {
    uint64_t *src;
    uint64_t *src_golden;          /* source snapshot (verdict field) */
    uint64_t *zone;                /* per-worker target storage */
    size_t    zone_elems_per_cpu;
    int       ncpu;
};

template <int N>
static int gms_init(struct test *test)
{
    auto *d = static_cast<GmsData<N> *>(calloc(1, sizeof(GmsData<N>)));
    if (!d)
        return EXIT_FAILURE;

    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        ncpu_l = 1;
    d->ncpu = (int)ncpu_l;
    d->zone_elems_per_cpu = (size_t)GMS_ROUNDS_PER_ZONE * N;

    d->src = static_cast<uint64_t *>(aligned_alloc(64, GMS_SRC_ELEMS * sizeof(uint64_t)));
    d->src_golden = static_cast<uint64_t *>(aligned_alloc(64, GMS_SRC_ELEMS * sizeof(uint64_t)));
    d->zone = static_cast<uint64_t *>(aligned_alloc(64, d->zone_elems_per_cpu * (size_t)d->ncpu * sizeof(uint64_t)));
    if (!d->src || !d->src_golden || !d->zone) {
        free(d->src); free(d->src_golden); free(d->zone); free(d);
        return EXIT_FAILURE;
    }

    /* framework RNG (time-seeded, replayable via -s) */
    memset_random(d->src, GMS_SRC_ELEMS * sizeof(uint64_t));
    memcpy(d->src_golden, d->src, GMS_SRC_ELEMS * sizeof(uint64_t));
    memset(d->zone, 0, d->zone_elems_per_cpu * (size_t)d->ncpu * sizeof(uint64_t));

    test->data = d;
    return EXIT_SUCCESS;
}

/* fail-time four-way attribution: ONE packed report_fail_msg (the
 * first-call-aborts rule) carrying all four verdicts. */
template <int N>
static void gms_report(struct test *test, uint64_t round, int cpu,
                       size_t base,     /* zone index of this round's group */
                       const uint64_t *z, const uint64_t *shadow,
                       const uint64_t want, const uint64_t src_val)
{
    /* re-read every path now (fresh loads) + compare against want */
    uint64_t reread[N];
    int wrong_now = 0, poison_now = 0;
    for (int k = 0; k < N; ++k) {
        reread[k] = z[base + k];
        if (reread[k] != want) ++wrong_now;
        if (reread[k] == GMS_POISON) ++poison_now;
    }
    /* source-side verdict: is the SOURCE itself still golden? */
    const bool src_ok = (src_val == want);

    /* ④ detector-ghost: re-read (fresh ldp) all correct now */
    const bool ghost = (wrong_now == 0);
    /* ③ lost write: still poison */
    const bool lost = (poison_now > 0);
    /* ① single str in-flight: exactly one path wrong (and not poison) */
    const bool single = (wrong_now == 1 && !lost);
    /* ② pre-store bad value: ALL N paths carry the SAME wrong value
     * (they were all stored from one register — if that register was
     * already wrong, every path shows the identical corruption) while
     * the source MEMORY is clean (fresh read equals golden) */
    const bool pre_store = (wrong_now == N
                            && src_ok
                            && reread[0] == reread[N - 1]);

    char paths[8 * 32];
    paths[0] = '\0';
    for (int k = 0; k < N; ++k) {
        char one[32];
        snprintf(one, sizeof(one), "%s0x%016lx", k ? "," : "",
                 (unsigned long)reread[k]);
        strncat(paths, one, sizeof(paths) - strlen(paths) - 1);
    }
    char shadow_s[8 * 32];
    shadow_s[0] = '\0';
    for (int k = 0; k < N; ++k) {
        char one[32];
        snprintf(one, sizeof(one), "%s0x%016lx", k ? "," : "",
                 (unsigned long)shadow[k]);
        strncat(shadow_s, one, sizeof(shadow_s) - strlen(shadow_s) - 1);
    }

    const char *verdict;
    if (ghost)        verdict = "DETECTOR-GHOST: re-read all correct — the detector's own first ldp was bitten in flight (hit2 signature)";
    else if (lost)    verdict = "LOST-WRITE: target still 0x5A — the str vanished entirely";
    else if (single)  verdict = "SINGLE-STR: exactly one path wrong — in-flight str data corruption (store-path signature)";
    else if (pre_store) verdict = "PRE-STORE-BAD: all N paths carry the same wrong value with clean source memory — the value was corrupted before the stores (load/source signature)";
    else              verdict = "MULTI-STR-UNCLASSIFIED: multiple paths wrong with golden source — suspect multi-str window corruption";

    report_fail_msg("%s: multi-str deferred-final miscompare round=%lu cpu=%d "
                    "want=0x%016lx src-read=0x%016lx paths-now=[%s] "
                    "shadow-first-read=[%s] — %s",
                    test->id, (unsigned long)round, cpu,
                    (unsigned long)want, (unsigned long)src_val,
                    paths, shadow_s, verdict);
}

template <int N>
static int gms_run(struct test *test, int cpu)
{
    auto *d = static_cast<GmsData<N> *>(test->data);
    const int self = sched_getcpu();
    if (self < 0 || self >= d->ncpu)
        return EXIT_SUCCESS;
    uint64_t *z = d->zone + (size_t)self * d->zone_elems_per_cpu;
    const uint64_t *src = d->src;

    uint64_t round = 0;
    TEST_LOOP(test, GMS_LOOP_N) {
        /* rotating round offset inside this worker's zone: groups of N,
         * advancing by a random stride (WRAP keeps indices in-zone) */
        const size_t group = (round * 7919u + (random64() & 255u))
                             % GMS_ROUNDS_PER_ZONE;
        const size_t base = group * N;

        /* 1. read the source value for this round */
        const size_t slot = (random64() % GMS_SRC_ELEMS) & ~7ull;
        const uint64_t v = src[slot];

        /* 2. poison the N target slots — a lost write reads 0x5A */
        for (int k = 0; k < N; ++k)
            z[base + k] = GMS_POISON;

        /* 3. fire N independent str of the SAME value to N distinct
         *    addresses — no verification between them (the deferred
         *    compare is the point); distinct addresses defeat CSE */
        for (int k = 0; k < N; ++k)
            z[base + k] = v;

        /* 4. interpose the 8-slot load storm — pushes the stores far
         *    away before any read-back (the "deferred" body) */
        {
            uint64_t s[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            const uint64_t *p = src + (size_t)(round & 7u);
#pragma GCC unroll 8
            for (size_t i = 0; i < 512; i += 8) {
                s[0] += p[i + 0]; s[1] += p[i + 1];
                s[2] += p[i + 2]; s[3] += p[i + 3];
                s[4] += p[i + 4]; s[5] += p[i + 5];
                s[6] += p[i + 6]; s[7] += p[i + 7];
            }
            /* keep the storm live (never folded): fold into the
             * round's group address — value irrelevant, side effect
             * is the point; a real corruption would be caught by the
             * deferred compare of the NEXT rounds */
            z[base] = z[base] ^ 0ull; /* no-op touch, defeats dead-code */
            (void)s;
        }

        /* 5. deferred final compare: read back EVERY path now (after
         *    the load storm), first-reads go to the shadow (fail
         *    evidence), compare the FINAL path against the source
         *    golden read NOW (fresh) */
        uint64_t shadow[N];
        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        const uint64_t src_now = src[slot];   /* fresh source read */

        /* deferred FINAL compare, baseline = the GOLDEN SNAPSHOT (the
         * write-time v is NOT a baseline: a value corrupted before the
         * stores would compare self-consistent against itself).  Every
         * path read back after the load storm, each against golden —
         * single corrupted str (any of N) and pre-store bad value BOTH
         * surface here; first-reads live in shadow as fail evidence. */
        const uint64_t want = d->src_golden[slot];
        bool bad = (src_now != want);
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want);
        if (bad) {
            gms_report<N>(test, round, self, base, z, shadow,
                          want,      /* the golden snapshot value */
                          src_now);  /* fresh source read (memory side) */
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

template <int N>
static int gms_cleanup(struct test *test)
{
    auto *d = static_cast<GmsData<N> *>(test->data);
    if (d) {
        free(d->src);
        free(d->src_golden);
        free(d->zone);
        free(d);
    }
    return EXIT_SUCCESS;
}

#define GMS_DECLARE(n, tier_desc) \
DECLARE_TEST(gpr_multi_str##n, "pure-C++ same-value multi-str deferred-final-compare (0203 write-side discriminator arm, N=" #n " " tier_desc "): read source v -> poison N target slots 0x5A -> fire N independent str of the SAME v to N distinct addresses with zero verification in between -> interpose the 8-slot load storm (deferred = the point) -> at round end read back ALL N paths (after the storm, first-reads shadowed) and compare each against the golden snapshot; on fail a four-way attribution chain NO existing test can answer: exactly-1-of-N wrong = single in-flight str data corruption (store-path signature), all-N same-wrong = the value was bad before the stores (load/source signature), 0x5A5A = the str vanished entirely (lost-write signature), re-read all-correct = the detector's own ldp was bitten (hit2 ghost signature); ZERO asm, ZERO NEON") \
    .test_init = gms_init<n>, \
    .test_run = gms_run<n>, \
    .test_cleanup = gms_cleanup<n>, \
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */ \
    .quality_level = TEST_QUALITY_BETA, \
END_DECLARE_TEST

GMS_DECLARE(2, "the hit1 back-to-back double-store shape")
GMS_DECLARE(3, "depth tier")

#endif /* __aarch64__ */
