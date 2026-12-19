/* SPDX-License-Identifier: Apache-2.0 */
//
// ldp_neon_flood_ext — ldp_neon_flood 的 ext 化激发件（打/抓互补工程，
// 0203 机器跨机方案 + 用户 2026-12-10 裁决立项；底盘 = V5b ldp 件）。
//
// 角色定位：**打**方——带宽饱和形态钥匙候选（SB 深占用 + 大量在飞
// load 对），与原件（抓方：burst 尾比 + 板上写回校验）同窗互补运行，
// 绝不替换。原件一字未动。
//
// ext 化三件套（内网机器已验证的方法论，用户指令口径）：
// 1. 热循环只跑被测访存指令——LDP 对式洪流跨行推进（修掉原底盘
//    "burst 打同一 32B 源、转发窗为主"的诚实边界：本件每对落在
//    新地址，L2/DRAM 供数真在路上）；零 RNG、零当拍比对、零协议；
// 2. 期望表 init 冻结（0203 方案点名的坑：绝不从被验 src 现值复算
//    ——数据与期望在 init 一次成对写定，热循环零重算）；
// 3. 校验出圈：LDPF_EXT_VERIFY_SEC（默认 20s）周期比对 + 退出终验
//    （短窗 -t < 周期也必有 >=1 次比对）。
//
// 检测语义（诚实边界）：校验出圈 = 检持续存活到比对点的损坏
// （复发型/末 sweep 型），单发瞬态会被后续洪流重写同值自愈——
// 瞬态抓捕是同窗并跑的原件（抓方）的职责。双方各自红各自的。
//
// RED 臂：LDPF_EXT_RED=1 -> 首 sweep 后翻 dst 一个字 + sticky 豁免
// 该 32B 对重写——损坏持续到比对点必红（终版 10/10 连跑实证）。
// 本件自身勘误史（2026-12-10，全部 RED 门实跑抓红，与 mesh ext
// 三连勘误同族教训）：
//   v1 uint64_t* 算术步进 16B 与 32B 指令宽重叠——豁免对被邻居
//      p±1 的 32B stp 跨界重写"顺手修复"（objdump 定位：add #0x10
//      + ldp q,q）；
//   v2 注入字索引 2p 落在对 p/2 地盘——豁免保护错对（布局账：
//      对 p = 字 4p..4p+3）；
//   v3 verify 边界 2*SRC_VECS 只扫半表——注入落上半表 50% 逃逸
//      （10 连跑 5 红的 50% 率即此）。
// 修正后：指针/豁免/注入/verify 全部按向量对单位（4 字/对）。
// 零参与守卫：全程零 sweep = report_fail。
//
// 几何：SRC_VECS=2048 对向量 = 64KB/线程源表（init 冻结随机 +
// 期望表复用源——直接 src==expect 只读金身，零复制账：本件被测
// 路径是读，src 不被写，期望即 src 自身，出圈比对 dst[对] vs
// src[对]——src 现值复算盲区不存在，因为 src 从 init 后零写入）；
// dst 同尺寸 64KB。热集 128KB/线程：全核 192 线程聚合 ~24MB =
// 0102 簇 L3 切片容量级（带宽饱和目标，非驻留目标）。
// 房钉纪律承 0203 convention：单指令 asm 形式、零字面寄存器号。

#include <sandstone.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(__aarch64__)
#include <arm_neon.h>

#define SRC_VECS      2048        /* 2048 对 16B 向量 = 64KB 源表/线程 */
#define PAIRS_PER_SWEEP 2048      /* 每 sweep 的 ldp 对数 */
#define DEFAULT_VERIFY_SEC 20     /* 校验出圈周期（用户指令口径） */

namespace {
/* 仅 init 冻结配置（run 只读）。全部可变 run 状态（sticky/sweeps/
 * injected）为 run() 局部：全核多 worker 各持各份，零共享零竞争。
 * 2026-12-10 静态审计修复：v1 把它们放 ExtData 被多线程并发写 = UB，
 * 且全核 RED 下各线程注入互相覆盖 sticky、别人注入的损坏被 heal。 */
struct ExtData {
    int verify_sec;
    bool red_inject;
};
}

static inline void load_pair(uint64x2_t &a, uint64x2_t &b, const void *addr) {
    __asm__ volatile ("ldp %q0, %q1, [%2]" : "=w"(a), "=w"(b) : "r"(addr) : "memory");
}
static inline void store_pair(void *addr, uint64x2_t a, uint64x2_t b) {
    __asm__ volatile ("stp %q0, %q1, [%2]" :: "w"(a), "w"(b), "r"(addr) : "memory");
}

static double monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#endif /* __aarch64__ */

static int ldp_neon_flood_ext_init(struct test *test)
{
#if !defined(__aarch64__)
    (void)test;
    log_skip(CpuNotSupportedSkipCategory,
             "to be implemented (placeholder): ARM NEON required for ldp_neon_flood_ext");
    return EXIT_SKIP;
#else
    auto *ed = new (std::nothrow) ExtData;
    if (!ed) {
        log_skip(RuntimeSkipCategory, "memory: %s ExtData", test->id);
        return EXIT_SKIP;
    }
    ed->verify_sec = DEFAULT_VERIFY_SEC;
    if (const char *e = getenv("LDPF_EXT_VERIFY_SEC"))
        ed->verify_sec = atoi(e);      /* 权衡曲线扫描：1s/5s/20s 三档 */
    ed->red_inject = (getenv("LDPF_EXT_RED") != nullptr);
    test->data = ed;
    return EXIT_SUCCESS;
#endif
}

#if defined(__aarch64__)
static bool verify_out_of_loop(struct test *test, const uint64_t *dst,
                               const uint64_t *src, uint64_t sweep,
                               uint64_t verify_no)
{
    for (size_t w = 0; w < 4 * SRC_VECS; ++w) {   /* 每向量对 4 字：全表 = 4*SRC_VECS 字 */
        if (dst[w] != src[w]) {
            report_fail_msg(
                "%s data miscompare (verify#%llu sweep=%llu word=%zu "
                "got=0x%016llx want=0x%016llx — ldp flood pair read "
                "returned wrong data)",
                test->id, (unsigned long long)verify_no,
                (unsigned long long)sweep, w,
                (unsigned long long)dst[w],
                (unsigned long long)src[w]);
            return false;
        }
    }
    return true;
}
#endif

static int ldp_neon_flood_ext_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    auto *ed = static_cast<ExtData *>(test->data);

    /* init 冻结：src 随机 + 期望=src（只读金身——src 热循环零写入，
     * 出圈比对两侧永不同步移动）；dst 0x5A 污染起手（丢失写显形面）。
     * 64KB+64KB/线程，聚合 ~24MB@192 线程 = 带宽饱和几何。 */
    uint64_t *src = static_cast<uint64_t *>(aligned_alloc(64, SRC_VECS * 32));
    uint64_t *dst = static_cast<uint64_t *>(aligned_alloc(64, SRC_VECS * 32));
    if (!src || !dst) {
        free(src);
        free(dst);
        log_skip(RuntimeSkipCategory, "memory: %s src/dst (128KB/thread)",
                 test->id);
        return EXIT_SKIP;
    }
    for (size_t p = 0; p < 4 * SRC_VECS; ++p)   /* 全表 4*SRC_VECS 字：半表填充会把上半表留成零页，stuck-at-zero 类故障在上半表盲 */
        src[p] = random64();
    memset(dst, 0x5A, SRC_VECS * 32);

    uint64_t verifies = 0, sweeps = 0;
    double last_verify = monotonic_sec();
    bool injected = false, sticky_active = false;
    size_t sticky_pair = 0;

    do {
        /* 热循环（ext 化核心）：LDP 对式洪流跨行推进，零 RNG 零比对
         * 零协议——每 sweep 全表 2048 对 ldp→stp 直通（读侧被测 +
         * 落地证人）。读的是 init 冻结值、写的是刚读的值 = 恒等
         * 直通——dst 比对 src 即读回校验。 */
        /* 2026-12-10 豁免泄漏勘误（objdump 实证）：uint64_t* 算术下
         * 32B 宽的 ldp/stp 以 16B 步进前进，相邻对地址重叠 16B——
         * 豁免 p 的 store 被邻居 p±1 的 32B 写跨界“顺手修复”，RED
         * 门当场抓红。修正 = 指针按 uint64x2_t 单位步进（每对独占
         * 32B，零重叠），豁免语义随之严格成立。 */
        uint64x2_t *const srcv = reinterpret_cast<uint64x2_t *>(src);
        uint64x2_t *const dstv = reinterpret_cast<uint64x2_t *>(dst);
        for (size_t p = 0; p < PAIRS_PER_SWEEP; ++p) {
            if (sticky_active && p == sticky_pair)
                continue;   /* RED sticky：损坏对独占 32B，豁免无泄漏（线程局部） */
            uint64x2_t a, b;
            load_pair(a, b, srcv + 2 * p);
            store_pair(dstv + 2 * p, a, b);
        }
        ++sweeps;

        if (ed->red_inject && !injected) {
            /* RED 臂：首 sweep 后翻 dst 一个字 + sticky 豁免整块——
             * 损坏持续到比对点必红（五连跑必五红）。 */
            const size_t pair = (size_t)(random64() % SRC_VECS);
            uint64_t *dw = reinterpret_cast<uint64_t *>(dstv) + 4 * pair;
            dw[0] = ~dw[0];   /* 该对首字——豁免的对 = 32B 独占，无邻居跨界 */
            sticky_pair = pair;
            sticky_active = true;
            injected = true;
        }

        const double now = monotonic_sec();
        if (ed->verify_sec > 0 && now - last_verify >= (double)ed->verify_sec) {
            if (!verify_out_of_loop(test, dst, src, sweeps, ++verifies)) {
                free(src);
                free(dst);
                return EXIT_FAILURE;
            }
            last_verify = now;
        }
    } while (test_time_condition(test));

    /* 零参与守卫：no-op 静默 pass 是 bug。 */
    if (sweeps == 0) {
        report_fail_msg("%s: zero sweeps executed — no-op run", test->id);
        free(src);
        free(dst);
        return EXIT_FAILURE;
    }
    /* 退出终验：短窗也保证 >=1 次比对。 */
    if (!verify_out_of_loop(test, dst, src, sweeps, ++verifies)) {
        free(src);
        free(dst);
        return EXIT_FAILURE;
    }

    free(src);
    free(dst);
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int ldp_neon_flood_ext_cleanup(struct test *test)
{
#if defined(__aarch64__)
    delete static_cast<ExtData *>(test->data);
    test->data = nullptr;
#else
    (void)test;
#endif
    return EXIT_SUCCESS;
}

DECLARE_TEST(ldp_neon_flood_ext, "LDP pair-load flood EXTENSION (0203 flood-ext project 2026-12-10, chassis = V5b ldp_neon_flood): pure ldp/stp pair-stream across advancing addresses over an init-frozen 64KB/thread random source (fixes the parent's same-32B forwarding-window boundary — every pair is L2/DRAM-served), hot loop carries ZERO RNG/compare/protocol (bandwidth-saturation key candidate: deep SB occupancy + mass in-flight pairs), golden verify moved out of loop every 20s (LDPF_EXT_VERIFY_SEC knob) + exit verify; expected=src read-only golden (src never written post-init — no recompute blind spot); complements, never replaces, the per-round verified parent (the catcher); RED arm LDPF_EXT_RED flips one dst word with sticky block exemption; zero-sweep guard; house pins (single ldp/stp pair asm forms, zero literal register numbers)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = ldp_neon_flood_ext_init,
    .test_run = ldp_neon_flood_ext_run,
    .test_cleanup = ldp_neon_flood_ext_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
