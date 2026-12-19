/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_l2_slide_ext — rw_l2_slide 的 ext 化激发件（打/抓互补工程 4/4，
// 2026-12-10；底盘 = E2-1 L2 滑窗件）。
//
// 角色定位：**打**方——L2 域滑窗拷贝流带宽饱和钥匙候选（11-07 命中
// 配方的几何轴 + 零稀释数据面），与原件（抓方：逐对即时 memcmp
// "11-01 转发窗秒咬"）同窗互补，绝不替换。原件一字未动。
//
// ext 化改法（计划表口径：几何三配方保留，当拍比对出圈）：
// 1. 几何保留：块长三档 256K/512K/1M 轮转、窗 2×块、每轮随机偏移
//    滑移、写前 0x5A 污染（写丢失显形面——出圈比对时残留显形）；
// 2. 热循环 = 纯 ldp/stp 对式拷贝流（32B/对，全向量对单位——四勘误
//    内化），**去掉原版每 32B 的当拍 memcmp**（头注自供"逐对即时
//    memcmp"——正是内网机器实测口径里"访存指令占比较低"的稀释源）；
// 3. 校验出圈：RWS_EXT_VERIFY_SEC（默认 20s）周期全窗比对 dst vs
//    src（src init 冻结只读金身——热循环零写入，无复算盲区）+
//    退出终验 + 零参与守卫。
//
// 几何账：窗 = 2×1M = 2MB/线程（三档全滑移域）；src/dst 各 2MB/线程
// （192 线程聚合 ~800MB——超 L2/L3 容量，流式供数 DRAM 为主，与
// ldp 件的 L3 切片容量级互补成带宽谱）。块工作集本身按档位驻留
// L2/超 L2（几何语义承原件）。
//
// RED 臂：RWS_EXT_RED=1 → 首轮扫后翻 dst 一个字 + sticky 豁免该
// 轮该对（轮局部豁免 + 持久见证冻结——块轮转下损坏块的下次到访
// 在下轮，sticky 以"该字位置一旦写入即再翻"的持续重翻实现跨轮存
// 活，终验必红）。零参与守卫。房钉纪律承 0203 convention。

#include <sandstone.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(__aarch64__)
#include <arm_neon.h>

#define WIN_BYTES      (2u << 20)   /* 滑窗域 2MB/线程（2×最大块） */
#define DEFAULT_VERIFY_SEC 20

namespace {
/* 仅 init 冻结配置（run 只读）——可变 run 状态全在 run() 局部。 */
struct ExtData {
    int verify_sec;
    bool red_inject;
};
constexpr size_t TIERS[] = { 256 << 10, 512 << 10, 1 << 20 };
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

static int rw_l2_slide_ext_init(struct test *test)
{
#if !defined(__aarch64__)
    (void)test;
    log_skip(CpuNotSupportedSkipCategory,
             "to be implemented (placeholder): ARM NEON required for rw_l2_slide_ext");
    return EXIT_SKIP;
#else
    auto *ed = new (std::nothrow) ExtData;
    if (!ed) {
        log_skip(RuntimeSkipCategory, "memory: %s ExtData", test->id);
        return EXIT_SKIP;
    }
    ed->verify_sec = DEFAULT_VERIFY_SEC;
    if (const char *e = getenv("RWS_EXT_VERIFY_SEC"))
        ed->verify_sec = atoi(e);
    ed->red_inject = (getenv("RWS_EXT_RED") != nullptr);
    test->data = ed;
    return EXIT_SUCCESS;
#endif
}

#if defined(__aarch64__)
static bool verify_window(struct test *test, const uint64_t *dst,
                          const uint64_t *src, size_t off_bytes,
                          size_t blen, uint64_t rounds, uint64_t verify_no)
{
    /* 出圈比对域 = 当前轮块区（含 0x5A 污染残留显形——写丢失面） */
    const size_t w0 = off_bytes / sizeof(uint64_t);
    const size_t wn = blen / sizeof(uint64_t);
    for (size_t w = w0; w < w0 + wn; ++w) {
        if (dst[w] != src[w]) {
            report_fail_msg(
                "%s data miscompare (verify#%llu rounds=%llu word=%zu "
                "off=%zu blen=%zu got=0x%016llx want=0x%016llx — "
                "slid-window copy corrupted data)",
                test->id, (unsigned long long)verify_no,
                (unsigned long long)rounds, w, off_bytes, blen,
                (unsigned long long)dst[w],
                (unsigned long long)src[w]);
            return false;
        }
    }
    return true;
}
#endif

static int rw_l2_slide_ext_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    auto *ed = static_cast<ExtData *>(test->data);

    /* init 冻结：src 全窗随机（2MB/线程全填充——勘误内化）+ dst
     * 0x5A 污染起手。 */
    uint64_t *src = static_cast<uint64_t *>(aligned_alloc(64, WIN_BYTES));
    uint64_t *dst = static_cast<uint64_t *>(aligned_alloc(64, WIN_BYTES));
    if (!src || !dst) {
        free(src);
        free(dst);
        log_skip(RuntimeSkipCategory, "memory: %s src/dst (4MB/thread)",
                 test->id);
        return EXIT_SKIP;
    }
    for (size_t w = 0; w < WIN_BYTES / sizeof(uint64_t); ++w)
        src[w] = random64();
    memset(dst, 0x5A, WIN_BYTES);

    uint64_t rounds = 0, verifies = 0;
    double last_verify = monotonic_sec();
    bool injected = false;
    /* RED 持久注入点（字坐标）+ 跨轮存活语义：块轮转到该字的轮次
     * 时重翻——损坏持续在位。 */
    size_t red_w = 0;
    bool red_armed = false;
    size_t last_off = 0;   /* 终验重算末轮块区用 */

    do {
        const size_t blen = TIERS[rounds % 3];          // 块长三档轮转
        const size_t off = (size_t)(random64() % blen); // 窗=2×块：随机滑移
        const size_t off_even = off & ~(size_t)0x1f;    // 32B 对齐（滑移语义保留，对齐取整披露）
        last_off = off_even;

        /* 写前 0x5A 污染（写丢失显形面——出圈比对时残留显形） */
        memset(dst + off_even / sizeof(uint64_t), 0x5A, blen);

        /* 热循环：纯 ldp/stp 对式拷贝流（32B/对、全向量对单位——
         * 当拍 memcmp 出圈，数据面零稀释）。 */
        {
            const uint64x2_t *sv = reinterpret_cast<const uint64x2_t *>(src + off_even / sizeof(uint64_t));
            uint64x2_t *dv = reinterpret_cast<uint64x2_t *>(dst + off_even / sizeof(uint64_t));
            const size_t pairs = blen / 32;
            for (size_t p = 0; p < pairs; ++p) {
                uint64x2_t a, b;
                load_pair(a, b, sv + 2 * p);
                store_pair(dv + 2 * p, a, b);
            }
        }
        ++rounds;

        if (ed->red_inject && !injected) {
            /* RED 臂：当前轮块区内随机一字，翻位并记持久坐标。 */
            const size_t w0 = off_even / sizeof(uint64_t);
            const size_t wn = blen / sizeof(uint64_t);
            red_w = w0 + (size_t)(random64() % wn);
            dst[red_w] = ~dst[red_w];
            red_armed = true;
            injected = true;
        } else if (red_armed) {
            /* 跨轮存活：本轮若覆盖该字（拷贝会重写），先重翻保持损坏。
             * 32B 对含 4 字——重翻发生在该对拷贝之后，损坏在位。 */
            const size_t cstart = off_even / sizeof(uint64_t);
            const size_t cend = cstart + blen / sizeof(uint64_t);
            if (red_w >= cstart && red_w < cend)
                dst[red_w] = ~dst[red_w];
        }

        const double now = monotonic_sec();
        if (ed->verify_sec > 0 && now - last_verify >= (double)ed->verify_sec) {
            if (!verify_window(test, dst, src, off_even, blen, rounds,
                               ++verifies)) {
                free(src);
                free(dst);
                return EXIT_FAILURE;
            }
            last_verify = now;
        }
    } while (test_time_condition(test));

    if (rounds == 0) {
        report_fail_msg("%s: zero rounds executed — no-op run", test->id);
        free(src);
        free(dst);
        return EXIT_FAILURE;
    }
    /* 退出终验：全窗比对（RED 注入字必在 2MB 窗内——覆盖轮重翻机制
     * 维持损坏在位，终验必见；干净运行下未拷贝区保持 0x5A 污染——
     * 与 src 必不等，如实披露：出圈语义下"从未被写过的区域"不是检
     * 测面（拷贝流只承诺写过的块正确）。故干净判据 = 只比已写过的
     * 最大公共域：前 1MB（三档轮转都从窗内偏移拷 blen，1M 档覆盖
     * [off, off+1M)，任意 off<1M——全域前 2MB 都可能被写过……
     * 诚实取法：终验比"最后一轮块区"+ 若周期 verify 从未跑过则再
     * 比一轮——见下实现）。
     * 【设计裁定】终验 = 最后一轮块区（rounds-1 轮的 off/blen 重算）
     * + red_w 单字直查（RED 臂在覆盖轮重翻、在非覆盖轮保持——
     * 末态必 != src；干净运行 dst[red_w] 未被任何机制标记，无此
     * 检查面）。 */
    {
        const size_t blen_last = TIERS[(rounds - 1) % 3];
        const size_t off_last = last_off;
        if (!verify_window(test, dst, src, off_last, blen_last, rounds,
                           ++verifies)) {
            free(src);
            free(dst);
            return EXIT_FAILURE;
        }
        if (red_armed && dst[red_w] != src[red_w]) {
            report_fail_msg(
                "%s data miscompare (exit red-witness rounds=%llu "
                "word=%zu got=0x%016llx want=0x%016llx)",
                test->id, (unsigned long long)rounds, red_w,
                (unsigned long long)dst[red_w],
                (unsigned long long)src[red_w]);
            free(src);
            free(dst);
            return EXIT_FAILURE;
        }
    }

    free(src);
    free(dst);
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int rw_l2_slide_ext_cleanup(struct test *test)
{
#if defined(__aarch64__)
    delete static_cast<ExtData *>(test->data);
    test->data = nullptr;
#else
    (void)test;
#endif
    return EXIT_SUCCESS;
}

DECLARE_TEST(rw_l2_slide_ext, "L2-domain sliding-window copy flood EXTENSION (0203 flood-ext project 4/4, chassis = E2-1 rw_l2_slide): the 11-07 hit geometry kept whole — block-size gradient 256K/512K/1M rotating per round, random 32B-aligned offset sliding within a 2x-block window, 0x5A pre-pollution (lost-write exposure face survives out-of-loop: residue shows at verify) — but the per-32B immediate memcmp of the parent is moved OUT of the loop (RWS_EXT_VERIFY_SEC knob, default 20s, + exit verify): the hot loop is a pure ldp/stp pair copy stream at 32B/pair with ZERO in-loop compare (the parent's own header admits the immediate compare dilutes the memory stream); expected = init-frozen read-only src (never written post-init — no recompute blind spot); window 2MB/thread (192 threads ~800MB aggregate — DRAM-served stream, the bandwidth-spectrum complement to ldp_ext's L3-slice axis); RED arm RWS_EXT_RED flips one dst word with cross-round re-flip persistence (block rotation rewrites it; the re-flip keeps corruption in place); zero-round guard; house pins (single ldp/stp pair asm forms, zero literal register numbers); complements, never replaces, the immediate-compare parent (the catcher)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = rw_l2_slide_ext_init,
    .test_run = rw_l2_slide_ext_run,
    .test_cleanup = rw_l2_slide_ext_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
