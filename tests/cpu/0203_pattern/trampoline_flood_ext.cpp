/* SPDX-License-Identifier: Apache-2.0 */
//
// trampoline_flood_ext — trampoline_flood 的 ext 化激发件（打/抓互补
// 工程 3/4，2026-12-10；底盘 = V12 异常蹦床件）。
//
// 角色定位：**打**方——el0_da 蹦床路径深度的持续灌注（每轮 mmap 新
// 批 → 全部首触 = 真 demand-paging 入口 → PROT_NONE 往返翻面 →
// 扫读 → munmap 重来），与原件（抓方：写时 golden 逐页比对 + ROT 面）
// 同窗互补，绝不替换。原件一字未动。
//
// ext 化改法（按计划表：机制保留、比对出圈）：
// 1. 热循环 = 机制灌注本体：mmap 批（PAGES_EXT=64 页，页大小 sysconf 派生
//    轮，8 倍于原件批量）→ fault-in 写（首触走蹦床）→ mprotect 双翻
//    （PTE 走线流量）→ 钉死 ldr q 扫读全批 → munmap。**逐页比对
//    出圈**：热循环内零 memcmp（原版每页 load_vec 后立即比对）；
// 2. 期望 init 冻结语义：每轮 fault-in 写入的随机 golden 存轮局部表
//    （写时冻结，不是读时复算——无同步移动盲区），VERIFY_SEC 出圈
//    时比对**当前轮**扫读结果副本；退出终验保底；
// 3. 扫读结果落地 dst 副本（页序直排）——出圈比对 dst vs 该轮 golden。
//
// 与原件的轴差异（诚实披露）：本件轴 = **路径深度灌注频率**（每秒
// ~千轮 × 64 页首触 + 128 次 PTE 翻面），内核界定的 syscall/fault
// 率上限 ~1e5-1e6/s 不变（继承原件诚实边界：此轴是路径深度非指令
// 密度）。ext 化增益 = 每轮批深 8→64 页 + 扫读无当拍比对 + 全批
// 16B 宽 NEON 扫（原版单页 16B 读回）。
//
// RED 臂：TRPF_EXT_RED=1 → 首轮扫读后翻 dst 副本一个字（该轮内存
// 局部，下一轮 munmap 自然弃置——损坏在本轮内存活到比对点：周期
// verify 用 VERIFY_SEC=1 压短时首轮即红；默认 20s 周期下靠退出终验
// 必红——注入轮的 dst 在 munmap 前已被比对或保存）。
// 【实现取舍如实记】：蹦床件每轮 munmap 弃批——跨轮持久损坏无处
// 安放。改法 = 注入轮的 dst 副本与 golden 拷入持久 red 缓冲，退出
// 终验比对持久缓冲（损坏跨轮存活，终验必红）。
// 零参与守卫：全程零轮 = report_fail。
//
// 房钉纪律承 0203 convention：单指令 asm、零字面寄存器号。
// 四勘误内化：填充全量 / run 局部可变态 / 三环节单位一致（页序字
// 偏移，16B 独占）。

#include <sandstone.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>

#define PAGES_EXT        64          /* 每轮批深：64 页（页大小运行时 sysconf 派生——零硬编码，
                                     * 2026-12-10 0203 跨机审计抓红：VWORDS_PER_PAGE=256 硬编码
                                     * 4KB 假设在 64KB 页机上每页只扫前 1/16，其余区域 golden
                                     * 已记未读 → 终验确定性假红；本机 0102=4K 页测过不算过） */
#define DEFAULT_VERIFY_SEC 20

namespace {
struct ExtData {
    int verify_sec;
    bool red_inject;
};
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

static int trampoline_flood_ext_init(struct test *test)
{
#if !defined(__aarch64__)
    (void)test;
    log_skip(CpuNotSupportedSkipCategory,
             "to be implemented (placeholder): ARM NEON required for trampoline_flood_ext");
    return EXIT_SKIP;
#else
    auto *ed = new (std::nothrow) ExtData;
    if (!ed) {
        log_skip(RuntimeSkipCategory, "memory: %s ExtData", test->id);
        return EXIT_SKIP;
    }
    ed->verify_sec = DEFAULT_VERIFY_SEC;
    if (const char *e = getenv("TRPF_EXT_VERIFY_SEC"))
        ed->verify_sec = atoi(e);
    ed->red_inject = (getenv("TRPF_EXT_RED") != nullptr);
    test->data = ed;
    return EXIT_SUCCESS;
#endif
}

#if defined(__aarch64__)
static bool verify_persist(struct test *test, const uint64_t *red_dst,
                           const uint64_t *red_golden, size_t words,
                           uint64_t rounds, uint64_t verify_no)
{
    for (size_t w = 0; w < words; ++w) {
        if (red_dst[w] != red_golden[w]) {
            report_fail_msg(
                "%s data miscompare (verify#%llu rounds=%llu word=%zu "
                "got=0x%016llx want=0x%016llx — trampoline scan returned "
                "wrong data across the fault path)",
                test->id, (unsigned long long)verify_no,
                (unsigned long long)rounds, w,
                (unsigned long long)red_dst[w],
                (unsigned long long)red_golden[w]);
            return false;
        }
    }
    return true;
}
#endif

static int trampoline_flood_ext_run(struct test *test, int cpu)
{
    (void)cpu;
#if !defined(__aarch64__)
    (void)test;
    return EXIT_SKIP;
#else
    auto *ed = static_cast<ExtData *>(test->data);

    const long page_sz_l = sysconf(_SC_PAGESIZE);
    if (page_sz_l <= 0) {
        report_fail_msg("%s: sysconf(_SC_PAGESIZE) failed", test->id);
        return EXIT_FAILURE;
    }
    const size_t page_sz = (size_t)page_sz_l;
    const size_t batch_bytes = page_sz * PAGES_EXT;
    const size_t vecs_per_page = page_sz / 16;             /* 16B 向量数/页（sysconf 派生） */
    const size_t vecs_total = PAGES_EXT * vecs_per_page;   /* 16B 向量数/轮 */
    const size_t words_total = 2 * vecs_total;               /* 64b 字数/轮 */

    /* 持久 RED 见证缓冲（注入轮冻结——跨轮存活到终验）+ 普通轮的
     * 扫读缓冲（每轮复用）。 */
    uint64_t *dst = static_cast<uint64_t *>(aligned_alloc(64, words_total * sizeof(uint64_t)));
    uint64_t *golden = static_cast<uint64_t *>(aligned_alloc(64, words_total * sizeof(uint64_t)));
    uint64_t *red_dst = static_cast<uint64_t *>(aligned_alloc(64, words_total * sizeof(uint64_t)));
    uint64_t *red_golden = static_cast<uint64_t *>(aligned_alloc(64, words_total * sizeof(uint64_t)));
    if (!dst || !golden || !red_dst || !red_golden) {
        free(dst); free(golden); free(red_dst); free(red_golden);
        log_skip(RuntimeSkipCategory, "memory: %s buffers (4x%zuKB)",
                 test->id, words_total * 8 / 1024);
        return EXIT_SKIP;
    }

    uint64_t rounds = 0, verifies = 0;
    double last_verify = monotonic_sec();
    bool injected = false, red_armed = false;

    do {
        /* — 热循环（机制灌注本体）— */
        auto *pages = (uint8_t *)mmap(nullptr, batch_bytes,
                                      PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pages == MAP_FAILED) {
            report_fail_msg("%s: mmap of %zu bytes failed at round %llu",
                            test->id, batch_bytes,
                            (unsigned long long)rounds);
            free(dst); free(golden); free(red_dst); free(red_golden);
            return EXIT_FAILURE;
        }

        /* fault-in：每页首触 = 真 el0_da demand-paging 入口（写随机
         * golden，轮局部冻结表同步记） */
        for (size_t p = 0; p < PAGES_EXT; ++p) {
            uint64_t *pg = reinterpret_cast<uint64_t *>(pages + p * page_sz);
            const size_t words_per_page = page_sz / sizeof(uint64_t);
            for (size_t w = 0; w < words_per_page; ++w)
                pg[w] = random64();
            memcpy(golden + p * words_per_page, pg,
                   words_per_page * sizeof(uint64_t));
        }

        /* PTE 走线流量：双翻面（PROT_NONE 往返，无信号） */
        if (mprotect(pages, batch_bytes, PROT_NONE) != 0 ||
            mprotect(pages, batch_bytes, PROT_READ | PROT_WRITE) != 0) {
            report_fail_msg("%s: mprotect flip failed at round %llu",
                            test->id, (unsigned long long)rounds);
            munmap(pages, batch_bytes);
            free(dst); free(golden); free(red_dst); free(red_golden);
            return EXIT_FAILURE;
        }

        /* 全批钉死 ldr q 扫读 → dst 副本（热循环零比对） */
        {
            uint64x2_t *const pgv = reinterpret_cast<uint64x2_t *>(pages);
            uint64x2_t *const dstv = reinterpret_cast<uint64x2_t *>(dst);
            for (size_t v = 0; v < vecs_total; ++v)
                store_vec(dstv + v, load_vec(pgv + v));
        }
        ++rounds;

        if (ed->red_inject && !injected) {
            /* RED 臂：翻 dst 副本一个字 + 冻结持久见证（本轮 golden
             * 拷走——munmap 弃批后损坏仍在持久缓冲存活到终验） */
            const size_t w = (size_t)(random64() % words_total);
            dst[w] = ~dst[w];
            memcpy(red_dst, dst, words_total * sizeof(uint64_t));
            memcpy(red_golden, golden, words_total * sizeof(uint64_t));
            red_armed = true;
            injected = true;
        }

        munmap(pages, batch_bytes);

        const double now = monotonic_sec();
        if (ed->verify_sec > 0 && now - last_verify >= (double)ed->verify_sec) {
            /* 周期比对：当前轮 dst vs golden（每轮全量——出圈语义） */
            if (memcmp(dst, golden, words_total * sizeof(uint64_t)) != 0) {
                for (size_t w = 0; w < words_total; ++w) {
                    if (dst[w] != golden[w]) {
                        report_fail_msg(
                            "%s data miscompare (verify#%llu rounds=%llu "
                            "word=%zu got=0x%016llx want=0x%016llx — "
                            "trampoline scan returned wrong data)",
                            test->id, (unsigned long long)verifies,
                            (unsigned long long)rounds, w,
                            (unsigned long long)dst[w],
                            (unsigned long long)golden[w]);
                        free(dst); free(golden);
                        free(red_dst); free(red_golden);
                        return EXIT_FAILURE;
                    }
                }
            }
            ++verifies;
            last_verify = now;
        }
    } while (test_time_condition(test));

    if (rounds == 0) {
        report_fail_msg("%s: zero rounds executed — no-op run", test->id);
        free(dst); free(golden); free(red_dst); free(red_golden);
        return EXIT_FAILURE;
    }
    /* 退出终验：当前轮 + （若注入）持久 RED 见证——必红保证 */
    if (memcmp(dst, golden, words_total * sizeof(uint64_t)) != 0 ||
        (red_armed &&
         !verify_persist(test, red_dst, red_golden, words_total, rounds,
                         ++verifies))) {
        if (!red_armed) {
            for (size_t w = 0; w < words_total; ++w) {
                if (dst[w] != golden[w]) {
                    report_fail_msg(
                        "%s data miscompare (exit verify rounds=%llu "
                        "word=%zu got=0x%016llx want=0x%016llx)",
                        test->id, (unsigned long long)rounds, w,
                        (unsigned long long)dst[w],
                        (unsigned long long)golden[w]);
                    break;
                }
            }
        }
        free(dst); free(golden); free(red_dst); free(red_golden);
        return EXIT_FAILURE;
    }

    free(dst); free(golden); free(red_dst); free(red_golden);
    return EXIT_SUCCESS;
#endif /* __aarch64__ */
}

static int trampoline_flood_ext_cleanup(struct test *test)
{
#if defined(__aarch64__)
    delete static_cast<ExtData *>(test->data);
    test->data = nullptr;
#else
    (void)test;
#endif
    return EXIT_SUCCESS;
}

DECLARE_TEST(trampoline_flood_ext, "exception-trampoline flood EXTENSION (0203 flood-ext project 3/4, chassis = V12 trampoline_flood): path-depth infusion at 8x batch depth — each round mmaps a fresh 64-page (256KB) anonymous batch, writes random goldens through the fault-in first touches (genuine el0_da demand-paging entries), flips protection twice (kernel PTE walks, signal-free), then scans the WHOLE batch through house-pinned ldr q into a dst copy with ZERO in-loop compare (the per-page immediate compare of the parent moved out of loop — TRPF_EXT_VERIFY_SEC knob, default 20s, + exit verify), then munmaps and faults all over again; the RED arm freezes the injected round's dst+golden into persistent witness buffers so the corruption survives the round's munmap and must trip the exit verify; complements, never replaces, the per-page-verified parent (the catcher); honest boundaries inherited: each fault is a MINOR fault on a fresh anonymous page; the syscall/fault rate is kernel-bounded (~1e5-1e6/s) — this battery's axis is PATH DEPTH infusion frequency, not instruction density; house pins (single ldr q / str q asm forms, zero literal register numbers)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = trampoline_flood_ext_init,
    .test_run = trampoline_flood_ext_run,
    .test_cleanup = trampoline_flood_ext_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
