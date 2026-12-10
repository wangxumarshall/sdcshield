#include <sandstone.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <atomic>
#ifdef __aarch64__
#include <arm_neon.h>

/*
 * mesh_upi_avx2_write_only_int 扩展版——一种扩展引擎（用户 2026-12-10
 * 指令），逐基座实例化，五件同引擎。
 * 本件基座：v5 = 1eb9ea31（2026-11-18 element-exact 形态 = 现役）。基座
 * 原版存档于本目录 mesh_upi_avx2_write_only_int_v5.cpp（md5 在案），本件为扩展实例。
 *
 * 扩展引擎（用户指令原文：提高访存密度、热循环只跑 vld1q/vaddq/vst1q
 * 三条指令、减少操作数依赖、golden 比对移出循环每 20 s 一次——
 * 基座热路径被随机数生成与内联校验主导，访存指令占比低）：
 *   1. 热循环每迭代 = 4 条互不依赖的 vld1q_s32→vaddq_s32→vst1q_s32
 *      链（64 B 纯数据面），零 RNG、零内联比对；加数常量 vdupq
 *      循环外提升，整循环只有这三种数据面指令（循环控制开销除外）；
 *   2. 依赖削减：4 条独立链交错（对比基座 RNG→store→load→compare
 *      串行链）；store 只依赖本链 add，add 只依赖本链 load；
 *   3. golden 比对出圈：默认每 20 s 一次（MESHWO_INT_EXT_VERIFY_SEC
 *      可覆写，冒烟可压短；<=0 = 关周期比对），由 src 标量独立复算
 *      expected = src[i] + kAdd（无符号回绕加 = vaddq_s32 硬件语义，
 *      避开有符号溢出 UB）——NEON 主路 vs 标量金身双路互检
 *      （supplement 族范式）；退出时终验一次（短窗 -t < 20 s 也必
 *      有 >=1 次比对）。
 *
 * 几何（承基座）：4 MB/线程写窗（1M int32）。扩展双缓冲 src+dst =
 * 8 MB/线程足印（src 只读随机源 = 复算基准；dst 被检写入面，0x5A
 * 污染起手 = 丢失写检测面）；热集 8 MB >> 512 KB 私有 L2，写读双向
 * 皆 L3/DRAM 供数（L3 几何注记承 v3 基座头注：920 分布式 L3 24 MB/
 * 24 核簇，全簇 24 线程时聚合 192 MB 切片，写以流式+驱逐为主）。
 * src 取框架 per-thread RNG（-s 可复现，承 v5 基座 H14' 强化）。
 *
 * 诚实边界（检测面取舍，如实声明）：
 *   - 终态校验语义：两次比对之间 dst 每轮被重写，单发瞬态写坏会被
 *     下一轮正确重写覆盖——本扩展检持续性/末轮损坏（steering、地址
 *     译码、顽固位、丢失写），不检单发瞬态（那是 v1 基座立即读回
 *     形态的领地，且 v1 只看 store 转发窗）。检测面与基座互补，
 *     非替代。
 *   - 检测面诚实声明（2026-12-10 0203 跨机审计纠偏）：src 侧持续
 *     损坏**不可见**——verify 期望从 src 现值复算，两侧同步移动
 *     （这是本件设计语义的固有边界：检 NEON 路径复发型损坏 + dst
 *     侧持续损坏/丢失写；src 持续损坏属 ECC/内核 RAS 领地）。早期
 *     头注"src 持续损坏由复算基准检出"为错误声明，特此更正。
 *
 * RED 臂（有效性门预留）：MESHWO_INT_EXT_RED=1 -> 首 sweep 后翻 dst
 * 一个比特并 sticky 豁免其所在 64 B 迭代块重写，损坏持续到比对点
 * 必红（签名 thread/verify#/sweep/int_idx/byte_off/lane/src/
 * expected/actual 全字段）。三连勘误史见注入点注（自愈注入/自追踪
 * 注入/向量号豁免错位均被 RED 门当场抓红）。
 * 零参与守卫：全程零 sweep = report_fail（no-op 静默 pass 是 bug）。
 */

#define PER_THREAD_INTS  (1 << 20)      /* 1M int32 = 4MB/线程（承基座几何） */
#define VECTOR_SIZE      4              /* int32x4 = 16B/向量 */
#define STREAMS          4              /* 4 条独立 ld->add->st 链 */
#define DEFAULT_VERIFY_SEC 20           /* golden 比对周期：20 s（用户指令） */
static constexpr int32_t kAdd = INT32_C(0x1234567);

namespace { /* ODR: per-TU TestData (66-file same-name hazard, cf. e772741a) */
struct TestData {
    std::atomic<uint64_t> thread_idx;
    int verify_sec;
    bool red_inject;
    /* sticky/sweeps 等 run 可变状态已下沉 run() 局部（2026-12-10 静态
     * 审计修复：放共享 TestData 被全核多 worker 并发写 = UB，且全核
     * RED 下各线程注入互相覆盖 sticky、别人注入的损坏被 heal——
     * ldp_neon_flood_ext 同日同族病灶，两件同修）。 */
};
}

static double monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int mesh_upi_avx2_write_only_int_ext_init(struct test *test) {
    /* throwing-new OOM follows the repo T10 convention (cf. base): bad_alloc -> clean SKIP. */
    TestData *td;
    try {
        td = new TestData;
    } catch (const std::bad_alloc &) {
        log_skip(RuntimeSkipCategory, "memory: %s TestData", test->id);
        return EXIT_SKIP;
    }
    td->thread_idx.store(0, std::memory_order_relaxed);
    td->verify_sec = DEFAULT_VERIFY_SEC;
    if (const char *e = getenv("MESHWO_INT_EXT_VERIFY_SEC"))
        td->verify_sec = atoi(e);      /* 冒烟压短用；<=0 = 关周期比对（退出终验仍在） */
    td->red_inject = (getenv("MESHWO_INT_EXT_RED") != nullptr);
    test->data = td;
    return EXIT_SUCCESS;
}

/* golden 比对（循环外）：标量独立复算 expected = src[i] + kAdd（无符号
 * 回绕 = vaddq_s32 硬件语义）；首差即报，八字段签名。 */
static bool verify_element_exact(struct test *test, const int32_t *dst,
                                 const int32_t *src, int tid,
                                 uint64_t sweeps, uint64_t verify_no)
{
    for (size_t i = 0; i < (size_t)PER_THREAD_INTS; ++i) {
        const int32_t expected = (int32_t)((uint32_t)src[i] + (uint32_t)kAdd);
        if (dst[i] != expected) {
            report_fail_msg("%s data miscompare (thread %d verify#%llu "
                            "sweep=%llu int_idx=%zu byte_off=%zu lane=%zu "
                            "src=0x%08x expected=0x%08x actual=0x%08x)",
                            test->id, tid,
                            (unsigned long long)verify_no,
                            (unsigned long long)sweeps, i,
                            i * sizeof(int32_t), i % VECTOR_SIZE,
                            (uint32_t)src[i], (uint32_t)expected,
                            (uint32_t)dst[i]);
            return false;
        }
    }
    return true;
}

static int mesh_upi_avx2_write_only_int_ext_run(struct test *test, int cpu) {
    (void)cpu;
    auto *td = static_cast<TestData *>(test->data);

    const int tid = (int)td->thread_idx.fetch_add(1, std::memory_order_relaxed);

    /* 双缓冲：src 只读随机源（框架 per-thread RNG，-s 可复现）；dst 被检
     * 写入面（0x5A 污染起手）。golden 不落缓冲——比对时从 src 标量复算
     * （双路互检范式），足印 8 MB/线程，如实披露。 */
    int32_t *src = static_cast<int32_t *>(aligned_alloc(64, (size_t)PER_THREAD_INTS * sizeof(int32_t)));
    int32_t *dst = static_cast<int32_t *>(aligned_alloc(64, (size_t)PER_THREAD_INTS * sizeof(int32_t)));
    if (!src || !dst) {
        free(src);
        free(dst);
        log_skip(RuntimeSkipCategory, "memory: %s src/dst buffers (8MB/thread)", test->id);
        return EXIT_SKIP;
    }
    for (size_t i = 0; i < (size_t)PER_THREAD_INTS; ++i)
        src[i] = (int32_t)(uint32_t)random64();
    memset(dst, 0x5A, (size_t)PER_THREAD_INTS * sizeof(int32_t));

    /* 引擎自检（init 自检门思想）：首向量 NEON 结果 vs 标量复算——不等
     * 即引擎数学写错，红着拒跑，不静默跑错数据。 */
    {
        alignas(16) int32_t probe[VECTOR_SIZE] = {1, -2, 0x7ffffff, -0x40000000};
        const int32x4_t kcv = vdupq_n_s32(kAdd);
        const int32x4_t r = vaddq_s32(vld1q_s32(probe), kcv);
        alignas(16) int32_t out[VECTOR_SIZE];
        vst1q_s32(out, r);
        for (int j = 0; j < VECTOR_SIZE; ++j)
            if (out[j] != (int32_t)((uint32_t)probe[j] + (uint32_t)kAdd)) {
                report_fail_msg("%s: engine self-check failed at lane %d "
                                "(neon=0x%08x scalar=0x%08x) — engine bug, "
                                "refusing to run", test->id, j,
                                (uint32_t)out[j],
                                (uint32_t)((uint32_t)probe[j] + (uint32_t)kAdd));
                free(src);
                free(dst);
                return EXIT_FAILURE;
            }
    }

    const int32x4_t kcv = vdupq_n_s32(kAdd);
    const size_t stride = (size_t)VECTOR_SIZE * STREAMS;

    uint64_t sweeps = 0, verifies = 0;
    bool sticky_active = false;
    size_t sticky_iter = 0;
    double last_verify = monotonic_sec();
    bool injected = false;

    do {
        /* 热循环（用户 2026-12-10 指令）：每迭代 4 条互不依赖的
         * vld1q->vaddq->vst1q 链 = 64 B 纯数据面，零 RNG 零内联比对。
         * RED sticky 豁免：被注坏向量跳过 store，损坏存活到比对点。 */
        for (size_t i = 0; i + stride <= (size_t)PER_THREAD_INTS; i += stride) {
            if (sticky_active && i == sticky_iter)
                continue;   /* RED sticky：该 64 B 迭代块豁免重写，损坏存活到比对点 */
            const int32x4_t v0 = vld1q_s32(src + i + 0 * VECTOR_SIZE);
            const int32x4_t v1 = vld1q_s32(src + i + 1 * VECTOR_SIZE);
            const int32x4_t v2 = vld1q_s32(src + i + 2 * VECTOR_SIZE);
            const int32x4_t v3 = vld1q_s32(src + i + 3 * VECTOR_SIZE);
            vst1q_s32(dst + i + 0 * VECTOR_SIZE, vaddq_s32(v0, kcv));
            vst1q_s32(dst + i + 1 * VECTOR_SIZE, vaddq_s32(v1, kcv));
            vst1q_s32(dst + i + 2 * VECTOR_SIZE, vaddq_s32(v2, kcv));
            vst1q_s32(dst + i + 3 * VECTOR_SIZE, vaddq_s32(v3, kcv));
        }
        ++sweeps;

        if (td->red_inject && !injected) {
            /* RED 臂（2026-12-10 三连勘误后定稿）：首 sweep 后翻 dst 一个
             * 比特，损坏元素所在整迭代块（64 B）此后豁免重写，持续存活
             * 到比对点（= 检测器真实面对的持续性损坏形态）。
             * 勘误史：v1 翻 dst 无豁免 = 下轮 sweep 自愈；v2 翻 src =
             * 比对从 src 现值复算期望，两侧同步变；v3 按向量号豁免 =
             * 豁免只匹配迭代基础向量号（4 的倍数），随机落 v+1..v+3 时
             * 仍被重写——RED 门 1/4 概率假绿，不稳定门 = 假门。三版均
             * 被 RED 门实跑抓红（十门第 4 层价值三连实录）。 */
            const size_t elem = (size_t)(random64() % (uint64_t)PER_THREAD_INTS);
            dst[elem] = (int32_t)~(uint32_t)dst[elem];
            sticky_iter = (elem / (VECTOR_SIZE * STREAMS)) * (VECTOR_SIZE * STREAMS);
            sticky_active = true;
            injected = true;
        }

        const double now = monotonic_sec();
        if (td->verify_sec > 0 && now - last_verify >= (double)td->verify_sec) {
            if (!verify_element_exact(test, dst, src, tid, sweeps, ++verifies)) {
                free(src);
                free(dst);
                return EXIT_FAILURE;
            }
            last_verify = now;
        }
    } while (test_time_condition(test));

    /* 零参与守卫：全程零 sweep = no-op 假绿，红。 */
    if (sweeps == 0) {
        report_fail_msg("%s: zero sweeps executed (thread %d) — no-op run",
                        test->id, tid);
        free(src);
        free(dst);
        return EXIT_FAILURE;
    }
    /* 退出终验：短窗（-t < 周期）也保证 >=1 次比对。 */
    if (!verify_element_exact(test, dst, src, tid, sweeps, ++verifies)) {
        free(src);
        free(dst);
        return EXIT_FAILURE;
    }

    free(src);
    free(dst);
    return EXIT_SUCCESS;
}

static int mesh_upi_avx2_write_only_int_ext_finish(struct test *test) {
    delete static_cast<TestData *>(test->data);
    test->data = nullptr;
    return EXIT_SUCCESS;
}

#else
static int mesh_upi_avx2_write_only_int_ext_init(struct test *test) {
    (void)test;
    log_skip(CpuNotSupportedSkipCategory,
             "to be implemented (placeholder): ARM NEON required for mesh_upi_avx2_write_only_int_ext");
    return EXIT_SKIP;
}
static int mesh_upi_avx2_write_only_int_ext_run(struct test *test, int cpu) { (void)test; (void)cpu; return EXIT_SKIP; }
static int mesh_upi_avx2_write_only_int_ext_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }
#endif
DECLARE_TEST(mesh_upi_avx2_write_only_int_ext, "Mutual write stress MESH and UPI or Ring Interconnect and QPI (int32 NEON stores; EXTENSION 2026-12-10: 3-instruction hot loop vld1q/vaddq/vst1q x4 independent streams, out-of-loop scalar-recomputed golden verify every 20s + exit verify)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = mesh_upi_avx2_write_only_int_ext_init,
    .test_run = mesh_upi_avx2_write_only_int_ext_run,
    .test_cleanup = mesh_upi_avx2_write_only_int_ext_finish,
    .fracture_loop_count = -1,   /* never fracture: 8MB/sweep rework rounds carry real traffic (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
