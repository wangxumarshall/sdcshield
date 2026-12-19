/* SPDX-License-Identifier: Apache-2.0 */
//
// mmu_split_tlb_arm_real — mmu_split_tlb_arm 的同负载真覆盖版
// （supplement_real U10-1，旧件 tests/cpu/arm64/mmu_split_tlb_arm.cpp）。
//
// 保留的负载（与旧件逐项相同）：
// ①memfd 页别名一致性——单物理页 mmap NUM_ALIASES 个 VA（MAP_SHARED
//   同 fd），高汉明 golden 表轮换 + 25% 全随机经别名 0 写、全部别名
//   读回（64B str/ldr + 128B stp/ldp asm 钉死——指令形态对工具链可见）；
// ②跨页界 8B 双 TLB 查找（memfd 双页映射，page_end-4 跨页访问）+
//   行界 16B 分裂访问（line_end-8，页内 LSU/MMU 分裂路径）；
// ③大工作集 TLB 压力扫描（PRESSURE_PAGES 页，逐页一行 touch）。
// 修正的覆盖（旧件假覆盖点）：
// 旧件名义 "Large-ASID" —— ASID 由内核管理、EL0 不可控（审计 #8）。
// 真覆盖增量 = **翻译域切换轴**：压力区分 A/B 两半，每轮先
// madvise(DONTNEED) 打掉对侧半区再扫描本侧半区（页表撤销 + dTLB
// 失效 + PTW 重填的 churn——用户态可达的翻译域切换形态，批次 8
// mmu_domain_switch 的修正轴融入本件扫描负载），A/B 交替轮换。
// ASID EL0 不可控边界头注披露（同批 8）。
//
// 与批次 8 mmu_domain_switch 的分工：后者是 A/B 条带对打新设计，
// 本版保留旧件三面负载（别名/straddle/压力）+ 融入域切换轴。

#include <sandstone.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int NUM_ALIASES = 8;
constexpr size_t PRESSURE_PAGES = 8192;   // ~32MB（同旧件）

static const uint64_t GOLDEN_TABLE[] = {
    0x0000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0xAAAAAAAAAAAAAAAAULL,
    0x5555555555555555ULL, 0xAAAAAAAA55555555ULL, 0x55555555AAAAAAAAULL,
    0x0F0F0F0F0F0F0F0FULL, 0xF0F0F0F0F0F0F0F0ULL,
};
constexpr size_t GOLDEN_TABLE_SIZE =
    sizeof(GOLDEN_TABLE) / sizeof(GOLDEN_TABLE[0]);

// 旧件 asm 访问助手逐项保留（真实 str/ldr/stp/ldp 微操作）。
static inline void mmr_store64(void *addr, uint64_t val)
{
    __asm__ volatile("str %1, [%0]" : : "r"(addr), "r"(val) : "memory");
}

static inline uint64_t mmr_load64(const void *addr)
{
    uint64_t res;
    __asm__ volatile("ldr %0, [%1]" : "=r"(res) : "r"(addr) : "memory");
    return res;
}

static inline void mmr_store128(void *addr, uint64_t lo, uint64_t hi)
{
    __asm__ volatile("stp %2, %3, [%0]"
                     : : "r"(addr), "r"(0), "r"(lo), "r"(hi) : "memory");
}

static inline uint64_t mmr_load128_lo(const void *addr)
{
    uint64_t lo, hi;
    __asm__ volatile("ldp %0, %1, [%2]" : "=r"(lo), "=r"(hi) : "r"(addr));
    return lo;
}

static inline uint64_t mmr_load128_hi(const void *addr)
{
    uint64_t lo, hi;
    __asm__ volatile("ldp %0, %1, [%2]" : "=r"(lo), "=r"(hi) : "r"(addr));
    return hi;
}

} // namespace

static int mmr_init(struct test *test)
{
    (void)test;
    return EXIT_SUCCESS;   // 资源 in-run 管理（旧件形态保留）
}

static int mmr_run(struct test *test, int /*cpu*/)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    int ncpu = (ncpu_l > 0) ? (int)ncpu_l : 1;
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= ncpu)
        return EXIT_SUCCESS;

    const size_t page_size = 4096;

    // —— 旧件负载①底座：memfd 双页 + NUM_ALIASES 别名映射 ——
    int memfd = memfd_create("mmr_alias", 0);
    if (memfd < 0) {
        log_skip(OSResourceIssueSkipCategory,
                 "mmu_split_tlb_arm_real: memfd_create unavailable "
                 "(to be implemented (placeholder))");
        return EXIT_SKIP;
    }
    if (ftruncate(memfd, 2 * (off_t)page_size) != 0) {
        close(memfd);
        return -ENOMEM;
    }
    void *aliases[NUM_ALIASES] = {};
    for (int i = 0; i < NUM_ALIASES; ++i) {
        aliases[i] = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE,
                          MAP_SHARED, memfd, 0);
        if (aliases[i] == MAP_FAILED) {
            for (int j = 0; j < i; ++j)
                munmap(aliases[j], 2 * page_size);
            close(memfd);
            return -ENOMEM;
        }
    }

    // —— 旧件负载③底座 + 修正轴：压力区 A/B 半区（域切换对打）——
    size_t pressure_size = PRESSURE_PAGES * page_size;
    uint8_t *pressure = static_cast<uint8_t *>(mmap(
        nullptr, pressure_size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (pressure == MAP_FAILED) {
        for (int i = 0; i < NUM_ALIASES; ++i)
            munmap(aliases[i], 2 * page_size);
        close(memfd);
        log_skip(OSResourceIssueSkipCategory,
                 "mmu_split_tlb_arm_real: pressure mmap failed");
        return EXIT_SKIP;
    }

    int ret = EXIT_SUCCESS;
    uint64_t rounds = 0;
    do {
        // ——— 旧件负载①（逐项）：别名 golden 写读（64B + 128B）———
        static uint64_t golden_cycle = 0;
        uint64_t golden;
        if ((random32() & 3) == 0) {
            golden = random64();
        } else {
            golden = GOLDEN_TABLE[random32() % GOLDEN_TABLE_SIZE];
        }
        golden_cycle = (golden_cycle + 1) % GOLDEN_TABLE_SIZE;
        mmr_store64(aliases[0], golden);
        for (int a = 0; a < NUM_ALIASES; ++a) {
            uint64_t rd = mmr_load64(aliases[a]);
            if (rd != golden) {
                report_fail_msg("mmu_split_tlb_arm_real: page-alias %d read "
                                "%016llx want %016llx (translation-"
                                "coherency SDC)", a,
                                (unsigned long long)rd,
                                (unsigned long long)golden);
                ret = EXIT_FAILURE;
                break;
            }
        }
        if (ret != EXIT_SUCCESS)
            break;
        // 128B 别名对（stp/ldp 单指令 16B 翻译一致性——旧件负载）。
        uint64_t g_lo = GOLDEN_TABLE[(golden_cycle + 1) % GOLDEN_TABLE_SIZE];
        uint64_t g_hi = GOLDEN_TABLE[(golden_cycle + 3) % GOLDEN_TABLE_SIZE];
        mmr_store128(aliases[0], g_lo, g_hi);
        for (int a = 1; a < NUM_ALIASES; ++a) {
            uint64_t rlo = mmr_load128_lo(aliases[a]);
            uint64_t rhi = mmr_load128_hi(aliases[a]);
            if (rlo != g_lo || rhi != g_hi) {
                report_fail_msg("mmu_split_tlb_arm_real: page-alias %d 128B "
                                "mismatch lo=%016llx/%016llx hi=%016llx/"
                                "%016llx", a, (unsigned long long)rlo,
                                (unsigned long long)g_lo,
                                (unsigned long long)rhi,
                                (unsigned long long)g_hi);
                ret = EXIT_FAILURE;
                break;
            }
        }
        if (ret != EXIT_SUCCESS)
            break;

        // ——— 旧件负载②：跨页界 8B 双 TLB 查找（page_end-4）———
        // memfd 双页映射，别名 0 的第一页尾 4B + 次页首 4B = 单 ldr 8B
        // 双 TLB 查找（次页同 memfd 常驻）。
        uint8_t *pg0 = static_cast<uint8_t *>(aliases[0]);
        uint64_t sv = GOLDEN_TABLE[(golden_cycle + 5) % GOLDEN_TABLE_SIZE];
        mmr_store64(pg0 + page_size - 4, sv);
        uint64_t rv = mmr_load64(pg0 + page_size - 4);
        if (rv != sv) {
            report_fail_msg("mmu_split_tlb_arm_real: cross-page 8B dual-TLB "
                            "access mismatch %016llx vs %016llx",
                            (unsigned long long)rv,
                            (unsigned long long)sv);
            ret = EXIT_FAILURE;
            break;
        }
        // 行界 16B 分裂（line_end-8，页内单翻译分裂路径——旧件负载）。
        uint64_t c_lo = GOLDEN_TABLE[(golden_cycle + 7) % GOLDEN_TABLE_SIZE];
        uint64_t c_hi = GOLDEN_TABLE[(golden_cycle + 2) % GOLDEN_TABLE_SIZE];
        mmr_store128(pg0 + 2040, c_lo, c_hi);      // 行 31 尾 8B + 行 32 首 8B
        uint64_t r2lo = mmr_load128_lo(pg0 + 2040);
        uint64_t r2hi = mmr_load128_hi(pg0 + 2040);
        if (r2lo != c_lo || r2hi != c_hi) {
            report_fail_msg("mmu_split_tlb_arm_real: cross-line 16B split "
                            "mismatch");
            ret = EXIT_FAILURE;
            break;
        }

        // ——— 修正轴：A/B 半区翻译域对打（融入旧件压力扫描）———
        // 每轮打掉对侧半区（页表撤销+dTLB 失效）再扫描本侧半区
        // （PTW 重填）——A/B 交替 = 翻译域切换 churn（旧件恒扫描
        // 全区，无切换面）。
        uint8_t *half_a = pressure;
        uint8_t *half_b = pressure + pressure_size / 2;
        uint8_t *scan = (rounds & 1) ? half_b : half_a;
        uint8_t *drop = (rounds & 1) ? half_a : half_b;
        if (madvise(drop, pressure_size / 2, MADV_DONTNEED) != 0)
            continue;   // madvise 失败跳过本轮（不误报——批 8 纪律）
        for (size_t off = 0; off < pressure_size / 2; off += page_size) {
            mmr_store64(scan + off, golden ^ (uint64_t)off);
            uint64_t back = mmr_load64(scan + off);
            if (back != (golden ^ (uint64_t)off)) {
                report_fail_msg("mmu_split_tlb_arm_real: pressure page %zu "
                                "tag mismatch after domain flip",
                                off / page_size);
                ret = EXIT_FAILURE;
                break;
            }
        }
        if (ret != EXIT_SUCCESS)
            break;
        ++rounds;
    } while (test_time_condition(test));

    if (ret == EXIT_SUCCESS && rounds == 0) {
        report_fail_msg("mmu_split_tlb_arm_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    munmap(pressure, pressure_size);
    for (int i = 0; i < NUM_ALIASES; ++i)
        munmap(aliases[i], 2 * page_size);
    close(memfd);
    return ret;
}

static int mmr_finish(struct test *test)
{
    (void)test;   // 资源 in-run 管理（旧件形态保留）
    return EXIT_SUCCESS;
}

DECLARE_TEST(mmu_split_tlb_arm_real,
             "Translation-domain flip with page-alias coherence, REAL-LOAD "
             "port of the nominal mmu_split_tlb_arm (whose Large-ASID claim "
             "is EL0-unreachable — ASID is kernel-managed, disclosed): the "
             "original three faces are kept verbatim — memfd page aliased "
             "NUM_ALIASES ways with high-Hamming golden rotation through "
             "asm-pinned str/ldr/stp/ldp, the cross-page 8B dual-TLB "
             "access at page_end-4, and the 32MB pressure sweep — plus the "
             "coverage fix: the pressure region is split A/B and each round "
             "madvise(DONTNEED)s the opposite half before sweeping the "
             "near half (page-table revocation + dTLB invalidation + PTW "
             "refill churn — the userland-reachable translation-domain "
             "flip) (ARM64)")
    .test_init = mmr_init,
    .test_run = mmr_run,
    .test_cleanup = mmr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
