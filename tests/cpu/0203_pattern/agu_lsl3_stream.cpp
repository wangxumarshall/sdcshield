/* SPDX-License-Identifier: Apache-2.0 */
//
// agu_lsl3_stream — A 族 1/5：AGU 复合寻址流（基址+索引+移位）。
// 0203_pattern 工程（2026-12-07，25 件设计矩阵 A1）。
//
// 形态来源：0203 panic 取证序列②"快递链"的 `[x10, x25, lsl #3]`
// 寄存器索引+移位寻址——AGU 基址+索引+移位复合加法器路径。
// 零命中版（原仓 0203_test 13 件）全族 `ldr q0, [%1]` 纯基址，
// 此路径零覆盖——本族五件主打它。
//
// 负载：8B 元素表（自描述 tag magic|idx|gen）+ 洗牌索引表；每迭代
// asm 钉死复合寻址读，读值逐 tag 解码即时校验（流量型：连续多组
// 复合读，非追逐）。
// 检测：tag 三域任一不匹配即 BAD（槽/idx/gen/magic 全点名）。
//
// 框架形态：init 固定随机数据全线程共享 + golden 预计算 + run 每轮
// 比对。do-while；self_cpu 索引；cleanup 单消息。

#include <sandstone.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int AGU_ELEMS = 8192;          // 8B×8192 = 64KiB 表
constexpr uint64_t AGU_MAGIC = 0xA5D3ULL << 48;

struct AguState {
    uint64_t *elem = nullptr;            // 元素表（tag magic|idx|gen）
    uint32_t *idx = nullptr;             // 洗牌索引表（Fisher-Yates）
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline uint64_t agu_tag(uint32_t idx, uint32_t gen)
{
    return AGU_MAGIC | (uint64_t(gen) << 20) | idx;
}

} // namespace

static int agu_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new AguState();
    st->elem = static_cast<uint64_t *>(aligned_alloc(64,
        sizeof(uint64_t) * AGU_ELEMS));
    st->idx = static_cast<uint32_t *>(aligned_alloc(64,
        sizeof(uint32_t) * AGU_ELEMS));
    if (!st->elem || !st->idx) {
        free(st->elem); free(st->idx); delete st;
        return -ENOMEM;
    }
    // 元素表：tag（gen 固定 0——校验只认 gen==0）。
    for (int i = 0; i < AGU_ELEMS; ++i) {
        st->elem[i] = agu_tag(static_cast<uint32_t>(i), 0);
        st->idx[i] = static_cast<uint32_t>(i);
    }
    // Fisher-Yates 洗牌（框架 RNG）。
    for (int i = AGU_ELEMS - 1; i > 0; --i) {
        int j = (int)(random64() % (uint64_t)(i + 1));
        uint32_t t = st->idx[i];
        st->idx[i] = st->idx[j];
        st->idx[j] = t;
    }
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int agu_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<AguState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 流量型：每轮全表扫（非追逐——连续多组复合寻址读）。
        // worker 分片（无写冲突；本件纯读共享表）。
        for (int i = self_cpu; i < AGU_ELEMS; i += st->ncpu) {
            uint64_t ix = st->idx[i];   // 64 位传 "r"（32 位高位垃圾 → 野址）
            uint64_t got;
            // asm 钉窗：基址+索引+移位复合寻址（取证②形态）。
            __asm__ volatile(
                "ldr %0, [%1, %2, lsl #3]"
                : "=r" (got)
                : "r" (st->elem), "r" (ix)
                : "memory");
            uint64_t want = agu_tag(ix, 0);
            if (got != want) {
                ++bad;
                report_fail_msg(
                    "agu_lsl3_stream: slot %d idx %llu read %016llx want "
                    "%016llx — AGU indexed-load path returned wrong data "
                    "(cpu %d)",
                    i, (unsigned long long)ix, (unsigned long long)got,
                    (unsigned long long)want, self_cpu);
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

static int agu_finish(struct test *test)
{
    auto *st = static_cast<AguState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("agu_lsl3_stream: %llu bad reads survived to "
                        "cleanup (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("agu_lsl3_stream: no rounds at all");
        ret = EXIT_FAILURE;
    }

    free(st->elem);
    free(st->idx);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(agu_lsl3_stream,
             "AGU base+index+shift compound addressing stream (0203 panic "
             "forensic sequence-2 form [x10, x25, lsl #3], zero-covered "
             "by the zero-hit 13-variant family whose every load was plain "
             "[%1]): throughput-type full-table sweep of shuffled-index "
             "compound loads with per-tag immediate decode — the AGU "
             "compound adder path the forensics actually exercised (ARM64)")
    .test_init = agu_init,
    .test_run = agu_run,
    .test_cleanup = agu_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
