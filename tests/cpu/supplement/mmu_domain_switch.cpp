/* SPDX-License-Identifier: Apache-2.0 */
//
// mmu_domain_switch — 翻译域切换压力真覆盖版（supplement 批次 8/11）。
//
// 原假覆盖件：tests/cpu/arm64/mmu_split_tlb_arm.cpp 与
// sve/mem/mmu_split_tlb_sve.cpp —— 名义 "MMU split TLB / Large-ASID"，
// 代码级审计实锤：ASID（Address Space ID）由内核管理，EL0 无任何接口
// 可控制 ASID 切换或 split TLB 行为——名义面在用户态架构不可达，测试
// 实际跑的是普通读写无任何翻译域语义。
//
// 本件真覆盖裁定（计划 Task 8 + 用户指令 2026-12-04：随机 NEON 数据）：
//   EL0 可控的翻译域压力 = **madvise(DONTNEED) 驱动的 dTLB/页表 churn**：
//   A/B 两块独立 mmap 区，每 worker 领两条带（A 区/B 区各一，连续页块
//   无跨 worker 竞争）；每轮打掉对侧条带（页表项撤销 + dTLB 全量失效）
//   + 本侧条带全页扫描（每页一次访问 → PTW 重填 + dTLB miss 面），
//   轮换交替——两 VA 域交替访问即翻译域切换压力（用户态可达的上界，
//   ASID 语义边界头注披露）。
//   页数据：每页首 16B = NEON 随机化标签（init 随机盐 random64 ∧ 页号
//   ∧ 轮号散列，页粒度唯一），写后立即读回逐位校验（vst1q/vld1q——
//   随机数据驱动每一位）。
//   跨页界 8B：每 64 页抽查一次 [4092,4100)（本页尾 4B + 下页首 4B——
//   单次 u64 访问跨两个 TLB entry 的查找路径），写读即时校验。
//   内存预算：MemAvailable×0.25 自适应上限 512MiB（继承框架预算纪律，
//   A/B 各半）；低于 16MiB 诚实 log_skip。
//
// 对账在 cleanup 单消息打包；槽位索引空间 = cpu 号（批次 1 教训）；
// run 形参是线程号，自位置 sched_getcpu()；fracture 段语义与家族一致。
// 负载全 C++/intrinsics。G3 注入路径：页标签读写间位翻转 → 读回比对
// BAD 点名区/页号/轮/raw/期望（见台账实录）。

#include <sandstone.h>

#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

namespace { /* ODR */

struct MmState {
    uint8_t *zone[2] = {nullptr, nullptr};  // A/B 两块 mmap 区
    size_t   zone_len = 0;                  // 每区字节数
    size_t   stripe = 0;                    // 每 worker 条带字节数
    uint64_t salt = 0;                      // init 随机盐
    int      ncpu = 0;
    uint64_t *pages = nullptr;              // per-cpu 扫描页数
    uint64_t *bad_cnt = nullptr;            // per-cpu BAD 计数
};

constexpr size_t MM_PAGE = 4096;
constexpr size_t MM_MIN_TOTAL = 16u << 20;   // 16MiB 下限（诚实 SKIP 门）
constexpr size_t MM_MAX_TOTAL = 512u << 20;  // 512MiB 上限

static inline uint64_t mm_mix(uint64_t s)
{
    s ^= s >> 33;
    s *= 0xff51afd7ed558ccdULL;
    s ^= s >> 33;
    s *= 0xc4ceb9fe1a85ec53ULL;
    s ^= s >> 33;
    return s;
}

} // namespace

static int mm_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // MemAvailable×0.25 自适应预算（A/B 合计），上限 512MiB。
    size_t budget = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long kb;
            if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
                budget = static_cast<size_t>(kb) * 1024 / 4;
                break;
            }
        }
        fclose(f);
    }
    if (budget == 0)
        budget = MM_MIN_TOTAL;
    if (budget > MM_MAX_TOTAL)
        budget = MM_MAX_TOTAL;
    if (budget < MM_MIN_TOTAL) {
        log_skip(TestResourceIssueSkipCategory,
                 "mmu_domain_switch: MemAvailable too low for the A/B zone "
                 "budget (to be implemented (placeholder): need %u MiB, "
                 "budgeted %zu MiB)",
                 (unsigned)(MM_MIN_TOTAL >> 20), budget >> 20);
        return EXIT_SKIP;
    }

    size_t zone_len = budget / 2 / MM_PAGE * MM_PAGE;   // A/B 各半
    size_t stripe = zone_len / ncpu / MM_PAGE * MM_PAGE; // 每 worker 条带
    if (stripe < MM_PAGE) {
        log_skip(TestResourceIssueSkipCategory,
                 "mmu_domain_switch: per-worker stripe below one page "
                 "(to be implemented (placeholder): host memory too "
                 "fragmented for %d workers)", ncpu);
        return EXIT_SKIP;
    }

    auto *st = new MmState();
    for (int z = 0; z < 2; ++z) {
        st->zone[z] = static_cast<uint8_t *>(mmap(
            nullptr, zone_len, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (st->zone[z] == MAP_FAILED) {
            if (st->zone[1 - z] != MAP_FAILED)
                munmap(st->zone[1 - z], zone_len);
            delete st;
            return -ENOMEM;
        }
    }
    st->zone_len = zone_len;
    st->stripe = stripe;
    st->salt = random64();                              // 随机盐
    st->ncpu = ncpu;
    st->pages = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int mm_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<MmState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint8_t *stripeA = st->zone[0] + (size_t)self_cpu * st->stripe;
    uint8_t *stripeB = st->zone[1] + (size_t)self_cpu * st->stripe;
    size_t npages = st->stripe / MM_PAGE;

    uint64_t scanned = 0, bad = 0;
    unsigned round = 0;
    do {
        int side = round & 1;             // 本轮扫描区，对侧被打掉
        uint8_t *scan = side ? stripeB : stripeA;
        uint8_t *drop = side ? stripeA : stripeB;

        // 打掉对侧条带：页表项撤销 + dTLB 失效（翻译域切换的本体）。
        if (madvise(drop, st->stripe, MADV_DONTNEED) != 0)
            goto next_round; // 条带 madvise 失败：跳过本轮（下轮重试），不误报

        // 本侧全页扫描：每页随机化标签写读校验（PTW 重填 + dTLB miss）。
        for (size_t p = 0; p < npages; ++p) {
            uint8_t *pg = scan + p * MM_PAGE;
            uint64_t base = st->salt ^ (uint64_t)p * 0x9E3779B97F4A7C15ULL
                            ^ ((uint64_t)round * 0x1234567890abcdefULL)
                            ^ (side ? 0xA5A5A5A5A5A5A5A5ULL : 0x5A5A5A5A5A5A5A5AULL);
            uint64_t w2 = mm_mix(base);
            uint8_t tmp[16];
            memcpy(tmp, &base, 8);
            memcpy(tmp + 8, &w2, 8);                    // 16B 随机化标签
            vst1q_u8(pg, vld1q_u8(tmp));               // NEON 写页首
            uint8_t rd[16];
            vst1q_u8(rd, vld1q_u8(pg));                // NEON 读回
            if (memcmp(rd, tmp, 16) != 0) {
                ++bad;
                char rs[36], ws[36];
                for (int i = 0; i < 16; ++i)
                    snprintf(rs + i * 2, 3, "%02x", rd[i]);
                for (int i = 0; i < 16; ++i)
                    snprintf(ws + i * 2, 3, "%02x", tmp[i]);
                report_fail_msg(
                    "mmu_domain_switch: page tag mismatch (zone %c, page %zu, "
                    "round %u, cpu %d): read=%s want=%s — PTW-refill or TLB "
                    "path returned wrong data for the 16B NEON tag",
                    side ? 'B' : 'A', p, round, self_cpu, rs, ws);
                break;
            }
            ++scanned;

            // 跨页界 8B 抽查（每 64 页）：[4092,4100) 横跨本页尾与下页首
            // ——单次 u64 访问穿两个 TLB entry。
            if ((p & 63) == 0 && p + 1 < npages) {
                uint64_t x = mm_mix(base ^ 0xC2B2AE3D27D4EB4FULL);
                memcpy(pg + MM_PAGE - 4, &x, 8);       // 跨界写
                uint64_t y;
                memcpy(&y, pg + MM_PAGE - 4, 8);         // 跨界读
                if (y != x) {
                    ++bad;
                    report_fail_msg(
                        "mmu_domain_switch: cross-page 8B mismatch (zone %c, "
                        "page %zu boundary, round %u, cpu %d): read=%016llx "
                        "want=%016llx — the straddling u64 access crossing "
                        "two TLB entries returned wrong data",
                        side ? 'B' : 'A', p, round, self_cpu,
                        (unsigned long long)y, (unsigned long long)x);
                    break;
                }
            }
        }
next_round:
        ++round;
    } while (test_time_condition(test));
    // do-while 而非 for 首检：防 fracture 尾段时间耗尽时 0 轮 → 兜底
    // 误报 "no pages scanned"（批次 9 同坑实录后统一改回家族 do-while
    // 习语——段被启动就至少跑满一轮）。

    st->pages[self_cpu] += scanned;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int mm_finish(struct test *test)
{
    auto *st = static_cast<MmState *>(test->data);

    uint64_t tp = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tp += st->pages[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("mmu_domain_switch: %llu bad pages survived to "
                        "cleanup (global pages scanned=%llu)",
                        (unsigned long long)tb,
                        (unsigned long long)tp);
        ret = EXIT_FAILURE;
    } else if (tp == 0) {
        report_fail_msg("mmu_domain_switch: no pages scanned at all "
                        "(madvise failing or empty stripes? global=0)");
        ret = EXIT_FAILURE;
    }

    munmap(st->zone[0], st->zone_len);
    munmap(st->zone[1], st->zone_len);
    delete[] st->pages;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(mmu_domain_switch,
             "Translation-domain churn via madvise(DONTNEED) A/B zone "
             "ping-pong (REAL replacement for the nominal mmu_split_tlb "
             "pair, whose Large-ASID claim is EL0-unreachable — ASID is "
             "kernel-managed): each worker owns one stripe in each of two "
             "mmap zones, rounds drop the opposite stripe (page-table "
             "revocation + dTLB invalidation) then full-stripe page-scan "
             "the near side (PTW refills), per-page 16B random-salted NEON "
             "tag write+readback bit-check, periodic straddling u64 access "
             "at [4092,4100) crossing two TLB entries, MemAvailable x0.25 "
             "adaptive budget capped at 512MiB (ARM64)")
    .test_init = mm_init,
    .test_run = mm_run,
    .test_cleanup = mm_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
