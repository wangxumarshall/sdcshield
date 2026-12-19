/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_mrs_tls_base — A2 族 1/5：mrs 系统寄存器出基址→TLS 槽→派生索引。
// 0203 panic 六次验尸全部指向的入口形态（序列①）——mrs x0, tpidr_el0
// 出 TLS 基址（非通用寄存器基址源），从基址装载 tag 种子，派生复合
// 寻址索引读 tag 表。A 族 5 件全是通用指针基址——此路径零覆盖。
// 0203_pattern A2-1。
//
// asm 钉窗（两段分离，mrs 结果即装载基址——形态保真）：
//   mrs x0, tpidr_el0          // 基址来自系统寄存器读
//   ldr x10, [x0, #tls_off]     // 直接以 mrs 结果为基址装载
//   eor x11, x10, x_seed        // 种子派生索引
//   ldr x12, [x_table, x11, lsl #3]  // 复合寻址读 tag

#include <sandstone.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int MTB_ELEMS = 8192;
constexpr uint64_t MTB_MAGIC = 0xA6D1ULL << 48;

struct MtbState {
    uint64_t *table = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static thread_local uint64_t tls_seed_slot = 0;   // tpidr 基址命中的槽

static inline uint64_t mtb_tag(uint32_t idx)
{
    return MTB_MAGIC | idx;
}

} // namespace

static int mtb_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new MtbState();
    st->table = static_cast<uint64_t *>(aligned_alloc(64,
        sizeof(uint64_t) * MTB_ELEMS));
    if (!st->table) {
        delete st;
        return -ENOMEM;
    }
    for (int i = 0; i < MTB_ELEMS; ++i)
        st->table[i] = mtb_tag(static_cast<uint32_t>(i));
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int mtb_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<MtbState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // 预计算 TLS 槽相对 mrs 基址的偏移（run 外一次）：
    // __thread 变量地址 = tpidr_el0 基址 + tls_off。
    uint64_t tls_base0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r" (tls_base0));
    uint64_t tls_off =
        reinterpret_cast<uint64_t>(&tls_seed_slot) - tls_base0;

    uint64_t rounds = 0, bad = 0;
    uint64_t seed_key = random64();   // xor 键（轮外一次）
    do {
        // 每轮刷新 TLS 种子（写自己的槽——无竞争）。
        tls_seed_slot = random64();
        for (int rep = 0; rep < 64; ++rep) {
            // 段 1：mrs 出基址 + 直接装载（mrs 结果是装载基址本体）。
            uint64_t mrs_base, seed;
            __asm__ volatile(
                "mrs %0, tpidr_el0\n\t"
                "ldr %1, [%0, %2]"
                : "=&r" (mrs_base), "=r" (seed)
                : "r" (tls_off)
                : "memory");
            // 段 2：种子派生索引 → 复合寻址读 tag 表。
            uint64_t idx = (seed ^ seed_key) % MTB_ELEMS;
            uint64_t got;
            __asm__ volatile(
                "ldr %0, [%1, %2, lsl #3]"
                : "=r" (got)
                : "r" (st->table), "r" (idx)
                : "memory");
            if (got != mtb_tag(static_cast<uint32_t>(idx))) {
                ++bad;
                report_fail_msg(
                    "agu_mrs_tls_base: rep %d idx %llu read %016llx "
                    "want %016llx — the mrs-base compound load returned "
                    "wrong data (cpu %d)",
                    rep, (unsigned long long)idx,
                    (unsigned long long)got,
                    (unsigned long long)mtb_tag(
                        static_cast<uint32_t>(idx)), self_cpu);
                break;
            }
        }
        if (bad)
            break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int mtb_finish(struct test *test)
{
    auto *st = static_cast<MtbState *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_mrs_tls_base: %llu bad reads survived to "
                        "cleanup (rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_mrs_tls_base: no rounds at all");
        ret = EXIT_FAILURE;
    }
    free(st->table);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_mrs_tls_base,
             "mrs-base AGU form (A2-1 of the 0203 panic five-form "
             "supplement — forensic sequence-1, the form ALL SIX "
             "autopsies pointed at): mrs tpidr_el0 produces the load "
             "base (a NON-general-purpose base register source the "
             "original A family never touched), reads the TLS seed "
             "slot from that base, xors into a table index, "
             "compound-addressed per-tag decode (ARM64)")
    .test_init = mtb_init,
    .test_run = mtb_run,
    .test_cleanup = mtb_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
