/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_mrs_far_offset — A2 族 3/5：mrs 基址+大偏移梯度（TLS 邻域
// 合法域——偏移 {512,1K,2K,4K} 梯度跨越）。0203_pattern A2-3。

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int FO_ELEMS = 8192;
constexpr uint64_t FO_MAGIC = 0xA6D3ULL << 48;
constexpr size_t FO_GRADS[] = {512, 1024, 2048, 4096};
struct FoState { uint64_t *table; int ncpu; uint64_t *rounds, *bad; };
static thread_local uint8_t tls_zone[8192];   // 8KiB TLS 块（合法域）
static inline uint64_t fo_tag(uint32_t i) { return FO_MAGIC | i; } }

static int fo_init(struct test *test)
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if (n <= 0) return -ENOMEM;
    auto *st = new FoState();
    st->table = static_cast<uint64_t *>(aligned_alloc(64, 8 * FO_ELEMS));
    if (!st->table) { delete st; return -ENOMEM; }
    for (int i = 0; i < FO_ELEMS; ++i)
        st->table[i] = fo_tag(static_cast<uint32_t>(i));
    st->ncpu = static_cast<int>(n);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int fo_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<FoState *>(test->data);
    int self = sched_getcpu();
    if (self < 0 || self >= st->ncpu) return EXIT_SUCCESS;

    uint64_t b0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r" (b0));
    // TLS 区起点（线程栈合法域）。
    uint64_t zone_off = reinterpret_cast<uint64_t>(tls_zone) - b0;

    uint64_t rounds = 0, bad = 0;
    do {
        // TLS 区随机填充（每轮刷新——大偏移读的数据面）。
        for (size_t o = 0; o + 8 <= sizeof(tls_zone); o += 8) {
            uint64_t x = random64();
            memcpy(tls_zone + o, &x, 8);
        }
        for (int rep = 0; rep < 64; ++rep) {
            // mrs 基址 + 大偏移合成 → 装载。
            uint64_t base, got;
            // 大偏移梯度轮转（设计矩阵 A2-3 原文 {512,1K,2K,4K} 四档
            // 锚定）+ 档内 97 步长抖动——档位真切换，抖动保覆盖。
            // 上界 4096+511+8=4615 ≤ zone 8192，越界安全。
            size_t off = zone_off + FO_GRADS[rep & 3] + (rep * 97) % 512;
            __asm__ volatile(
                "mrs %0, tpidr_el0\n\t"
                "ldr %1, [%0, %2]"
                : "=&r" (base), "=r" (got)
                : "r" (off)
                : "memory");
            // 读回与 TLS 区该偏移的实际值比对（两路独立）。
            uint64_t want;
            memcpy(&want, tls_zone + (off - zone_off), 8);
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "agu_mrs_far_offset: rep %d off %zu read %016llx "
                    "want %016llx — mrs-base far-offset load wrong "
                    "(cpu %d)",
                    rep, off, (unsigned long long)got,
                    (unsigned long long)want, self);
                break;
            }
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self] += rounds;
    st->bad[self] += bad;
    return EXIT_SUCCESS;
}

static int fo_finish(struct test *test)
{
    auto *st = static_cast<FoState *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_mrs_far_offset: %llu bad reads (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_mrs_far_offset: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->table);
    delete[] st->rounds; delete[] st->bad; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_mrs_far_offset,
             "mrs-base far-offset gradient (A2-3 of the 0203 supplement): "
             "mrs tpidr_el0 base + offset gradients {512,1K,2K,4K} into "
             "the legal TLS-adjacent zone, dual-path compare against the "
             "independently-read TLS memory (ARM64)")
    .test_init = fo_init,
    .test_run = fo_run,
    .test_cleanup = fo_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
