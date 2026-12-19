/* SPDX-License-Identifier: Apache-2.0 */
//
// tls_neon_flood_ext — tls_neon_flood 的 ext 化激发件（打/抓互补工程
// 2/4，2026-12-10；底盘 = V5a TLS 件）。
//
// 角色定位：**打**方——带宽饱和形态钥匙候选（TLS 阵地址域上的纯读
// 洪流），与原件（抓方：burst 尾比 + ROT-ALU 验证面）同窗互补，
// 绝不替换。原件一字未动。
// 【诚实声明（2026-12-10 0203 跨机审计纠偏）】：块阵经指针数组钉死
// 后，热循环走通用 [base+index] 寻址——mrs tpidr 仅入口物化一次
// （objdump 实证 2 处），**不是** tpidr 密度路线；tpidr 密度轴由
// 谱系 A 的 tls_index_vortex（asm 钉 mrs 直通）承担。本件实际轴 =
// TLS 地址域 + L1/L2 供数的读洪流密度。
//
// ext 化三件套（承 1/4 件设计 + 首件静态审计升级的硬约束）：
// 1. 热循环只跑被测访存指令——**多个 __thread 块**（TLS 块阵，非原
//    件单块 32 连发）跨块推进的 ldr q 洪流：修掉原底盘"同块转发窗
//    为主"的诚实边界（每读落新地址，L1/L2 供数真在路上——TLS 块阵
//    容量级刻意小于 L2 以聚焦 tpidr 寻址密度而非 DRAM 带宽，与 ldp
//    件的 L3/DRAM 轴互补）；
// 2. 期望 init 冻结（TLS 块 init 时随机填充后只读；期望 = TLS 块自身
//    只读金身——热循环零写入，出圈比对两侧永不同步移动）；
// 3. 校验出圈：TLSF_EXT_VERIFY_SEC（默认 20s）+ 退出终验 + 零参与守卫。
//
// 首件四勘误全数内化（本件天然免疫 + 显式设计回避）：
// - 全向量对单位（本件 ldr q 单向量 16B，无"对"歧义）；
// - 豁免/注入/verify 三环节同单位（块阵下标 × 每块 2 字）；
// - run 可变状态全部 run() 局部（零共享零竞争）；
// - 填充边界 = 全表（TLS_BLOCKS*2 字）。
//
// RED 臂：TLSF_EXT_RED=1 -> 首 sweep 后翻 dst 一个字 + sticky 豁免
// 该 16B 块重写——损坏持续到比对点必红。dst 落常规堆（被测读路在
// TLS 侧；dst 只是读回落地证人，热循环 TLS->dst 直通）。
//
// 几何：TLS_BLOCKS=8192 块 × 16B = 128KB/线程 TLS 块阵（192 线程聚合
// ~24MB）；dst 同尺寸堆缓冲。0x5A 污染起手（丢失写显形面）。
// 房钉纪律承 0203 convention：单指令 asm、零字面寄存器号。

#include <sandstone.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(__aarch64__)
#include <arm_neon.h>

#define TLS_BLOCKS     8192        /* 8192 块 × 16B = 128KB TLS 阵/线程 */
#define DEFAULT_VERIFY_SEC 20

namespace {
/* 仅 init 冻结配置（run 只读）——可变 run 状态全在 run() 局部。 */
struct ExtData {
    int verify_sec;
    bool red_inject;
};

/* 块阵：真 __thread 存储（编译器物化 tpidr 相对寻址——被测路线本身）。
 * 每块 2 字对齐 16B，指针数组间接访问让热循环地址跨块推进。 */
static __thread uint64_t tls_blocks[TLS_BLOCKS * 2] __attribute__((aligned(16)));
}

static inline uint64x2_t load_vec(const void *addr) {
    uint64x2_t res;
    __asm__ volatile ("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}
static inline void store_vec(void *addr, uint64x2_t v) {
    __asm__ volatile ("str %q0, [%1]" :: "w"(v), "r"(addr) : "memory");
}

static double monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#endif /* __aarch64__ */

static int tls_neon_flood_ext_init(struct test *test)
{
#if !defined(__aarch64__)
    (void)test;
    log_skip(CpuNotSupportedSkipCategory,
             "to be implemented (placeholder): ARM NEON required for tls_neon_flood_ext");
    return EXIT_SKIP;
#else
    auto *ed = new (std::nothrow) ExtData;
    if (!ed) {
        log_skip(RuntimeSkipCategory, "memory: %s ExtData", test->id);
        return EXIT_SKIP;
    }
    ed->verify_sec = DEFAULT_VERIFY_SEC;
    if (const char *e = getenv("TLSF_EXT_VERIFY_SEC"))
        ed->verify_sec = atoi(e);
    ed->red_inject = (getenv("TLSF_EXT_RED") != nullptr);
    test->data = ed;
    return EXIT_SUCCESS;
#endif
}

#if defined(__aarch64__)
static bool verify_out_of_loop(struct test *test, const uint64_t *dst,
                               const uint64_t *src, uint64_t sweep,
                               uint64_t verify_no)
{
    /* 全表 = TLS_BLOCKS*2 字（块单位 2 字——豁免/注入/verify 三环节同单位） */
    for (size_t w = 0; w < 2 * TLS_BLOCKS; ++w) {
        if (dst[w] != src[w]) {
            report_fail_msg(
                "%s data miscompare (verify#%llu sweep=%llu word=%zu "
                "got=0x%016llx want=0x%016llx — tls flood read returned "
                "wrong data)",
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

static int tls_neon_flood_ext_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    auto *ed = static_cast<ExtData *>(test->data);

    /* init 冻结：TLS 块阵随机填充（全表 2*TLS_BLOCKS 字——首件勘误 1
     * 内化：半表填充 = 上半零页盲区）；期望 = TLS 块只读金身。dst 堆
     * 缓冲 0x5A 污染起手。 */
    uint64_t *const src = tls_blocks;          /* TLS 阵 = 被测读面 */
    for (size_t w = 0; w < 2 * TLS_BLOCKS; ++w)
        src[w] = random64();
    uint64_t *dst = static_cast<uint64_t *>(aligned_alloc(64, 2 * TLS_BLOCKS * sizeof(uint64_t)));
    if (!dst) {
        log_skip(RuntimeSkipCategory, "memory: %s dst (128KB/thread)", test->id);
        return EXIT_SKIP;
    }
    memset(dst, 0x5A, 2 * TLS_BLOCKS * sizeof(uint64_t));

    uint64_t verifies = 0, sweeps = 0;
    double last_verify = monotonic_sec();
    bool injected = false, sticky_active = false;
    size_t sticky_blk = 0;

    do {
        /* 热循环：跨块推进的 ldr q 洪流——TLS->dst 直通（读侧被测 =
         * tpidr 基址路线；写侧只是落地证人）。零 RNG 零比对零协议。 */
        for (size_t b = 0; b < TLS_BLOCKS; ++b) {
            if (sticky_active && b == sticky_blk)
                continue;   /* RED sticky：损坏块独占 16B，豁免无泄漏 */
            store_vec(dst + 2 * b, load_vec(src + 2 * b));
        }
        ++sweeps;

        if (ed->red_inject && !injected) {
            const size_t blk = (size_t)(random64() % TLS_BLOCKS);
            uint64_t *dw = dst + 2 * blk;
            dw[0] = ~dw[0];   /* 该块首字——豁免块 = 16B 独占 */
            sticky_blk = blk;
            sticky_active = true;
            injected = true;
        }

        const double now = monotonic_sec();
        if (ed->verify_sec > 0 && now - last_verify >= (double)ed->verify_sec) {
            if (!verify_out_of_loop(test, dst, src, sweeps, ++verifies)) {
                free(dst);
                return EXIT_FAILURE;
            }
            last_verify = now;
        }
    } while (test_time_condition(test));

    if (sweeps == 0) {
        report_fail_msg("%s: zero sweeps executed — no-op run", test->id);
        free(dst);
        return EXIT_FAILURE;
    }
    if (!verify_out_of_loop(test, dst, src, sweeps, ++verifies)) {
        free(dst);
        return EXIT_FAILURE;
    }

    free(dst);
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int tls_neon_flood_ext_cleanup(struct test *test)
{
#if defined(__aarch64__)
    delete static_cast<ExtData *>(test->data);
    test->data = nullptr;
#else
    (void)test;
#endif
    return EXIT_SUCCESS;
}

DECLARE_TEST(tls_neon_flood_ext, "TLS read flood EXTENSION (0203 flood-ext project 2/4, chassis = V5a tls_neon_flood): pure ldr q stream over a multi-block __thread array (8192 blocks x 16B = 128KB/thread TLS block-matrix), advancing address per load (fixes the parent's same-block forwarding-window boundary — every load is a fresh L1/L2-served fetch), hot loop carries ZERO RNG/compare/protocol (bandwidth-saturation key candidate on the TLS address domain, complementary to the L3/DRAM axis of ldp_neon_flood_ext; honest note 2026-12-10: the block matrix is accessed via pinned pointers so the loop runs generic [base+index] addressing — mrs tpidr materializes once at entry, this is NOT the tpidr-density route; that axis belongs to the lineage-A tls_index_vortex), golden verify out of loop every 20s (TLSF_EXT_VERIFY_SEC knob) + exit verify; expected = the read-only TLS matrix itself (never written post-init — no recompute blind spot); complements, never replaces, the burst-verified parent (the catcher); RED arm TLSF_EXT_RED flips one dst word with sticky block exemption; zero-sweep guard; house pins (single ldr q / str q asm forms, zero literal register numbers)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = tls_neon_flood_ext_init,
    .test_run = tls_neon_flood_ext_run,
    .test_cleanup = tls_neon_flood_ext_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
