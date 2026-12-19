/* SPDX-License-Identifier: Apache-2.0 */
//
// tls_branch_stress — TLS + 控制流高频切换（0203 双命中深分析判别臂，
// 纯 C++ 谱系 4/4）。
//
// 画像依据：6×SIGSEGV 的受害指令 = ldr w1,[tpidr+off]（TLS 名牌读，
// 全值替换 0xd6528387）；11-07 panic 的受害 = ret_to_user 上下文恢复
// 装载（lr/sp 归零——控制流面）。本件把两个面钉成压力：高频 noinline
// 函数调用（每次调用真实 stp/ldp 恢复 lr/fp = 上下文恢复面的用户态
// 同构）×leaf 内密读 thread_local 数组（tpidr_el0 基址材料化 + 大批
// TLS 偏移装载）。
//
// 与现有 TLS 件的判别差异：tls_neon_flood（NEON 房钉读洪流，仅密度
// 轴）无调用返回面；trampoline_flood（内核侧蹦床=序列④原文）非用户
// 态调用返回。本件=用户态调用返回 + TLS 的纯 C++ 组合，矩阵空档
// （0203 审阅确认）。
//
// 金身纪律（eigen per-thread golden 同款）：thread_local 数组每 worker
// 独立——init 只存种子材料（框架 RNG 派生字段），worker 首入惰性自建
// tlv + 自己的期望值（同源派生，两遍一致），之后只比对。坏值显形面：
// 双金身 Σ/⊕ + 金身副本 memcmp 判决字段（同 1/4 件：clean=在途实锤
// / dirty=存储路——hit1 两义自动化）。fail 报文带 round/首错索引。
//
// 随机性：框架 RNG（random64 时间播种，-s 可重放）——0203 审阅建议
// 3 采纳。随机种子材料存 struct → 各 worker 独立 mt19937_64 派生
// tlv（fork-per-test 模型下 per-worker 不可在 init 预置——thread_local
// 雷）。
//
// 纯 C++ 纪律：零内联汇编、零 NEON 内建（用户明令）；本件编译于
// 禁自动向量化独立库（tests_0203_gpr_storm，见 3/4 件提交）。
// TEST_LOOP N=周期数语义（1/4 件 v2 教训）。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "sandstone.h"

#include <cstdint>
#include <cstring>
#include <pthread.h>
#include <random>

#if !defined(__aarch64__)
static int tbs_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(tls_branch_stress, "pure-C++ TLS + control-flow call/return stress (0203 deep-analysis discriminator arm 4/4): the six-SIGSEGV victim load was the TLS name-plate read (full-value replacement garbage) and the 11-07 panic victim was the ret_to_user context restore (lr/sp zeroed) — this arm pins both faces in user space: high-frequency noinline calls (a real stp/ldp lr/fp save/restore per call, the userland twin of the context-restore face) whose leaf densely reads a thread_local array (compiler-materialized tpidr_el0 base + a burst of TLS-offset loads); per-worker lazy golden (eigen per-thread discipline: init stores seed material only, each worker derives its own tlv + expectation from the same source), dual-evidence verify (sum+xor goldens + golden-copy memcmp verdict field: clean = in-flight, dirty = store path — the hit1 ambiguity automated); framework RNG; distinct from tls_neon_flood (NEON density axis, no call/return) and trampoline_flood (kernel-side); ZERO asm, ZERO NEON")
    .test_init = tbs_skip,
    .test_run = tbs_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t TBS_TLV_ELEMS = 1 << 12;     /* 4096 uint64_t per worker */
constexpr int     TBS_CALLS    = 512;         /* noinline calls per period */
constexpr int     TBS_LOOP_N   = 64;          /* TEST_LOOP cycles per time
                                              * check — N is CYCLES
                                              * (1/4 lesson) */
}

/* thread_local array: per-worker storage, lazily built in run (the
 * fork-per-test model runs workers as threads of one child — init
 * cannot prefill a thread_local it never executes on). */
static thread_local uint64_t tbs_tlv[TBS_TLV_ELEMS];
static thread_local bool     tbs_tlv_ready = false;
static thread_local uint64_t tbs_golden_sum = 0;
static thread_local uint64_t tbs_golden_xor = 0;

struct TbsData {
    uint64_t seed_material;    /* one random64() draw, shared by workers */
};

/* the leaf: noinline (guaranteed real stp/ldp lr/fp per call) + dense
 * thread_local reads (tpidr-based addressing) + mixed ALU on the loads.
 * Both reductions are FULL-set (sum and xor over every element) —
 * return value is call-invariant by construction (the v1 bug was a
 * phase-rotated xor SUBSET against a fixed full-set golden: first
 * call deterministic red).  noinline + thread_local globals keep the
 * compiler from folding the call. */
static __attribute__((noinline)) uint64_t tbs_leaf(void)
{
    uint64_t s = 0, x = 0;
    for (size_t i = 0; i < TBS_TLV_ELEMS; i += 8) {
        s += tbs_tlv[i + 0] + tbs_tlv[i + 1]
           + tbs_tlv[i + 2] + tbs_tlv[i + 3]
           + tbs_tlv[i + 4] + tbs_tlv[i + 5]
           + tbs_tlv[i + 6] + tbs_tlv[i + 7];
        x ^= tbs_tlv[i + 0] ^ tbs_tlv[i + 1] ^ tbs_tlv[i + 2] ^ tbs_tlv[i + 3]
           ^ tbs_tlv[i + 4] ^ tbs_tlv[i + 5] ^ tbs_tlv[i + 6] ^ tbs_tlv[i + 7];
    }
    return s ^ x;
}

static int tbs_init(struct test *test)
{
    auto *d = static_cast<TbsData *>(calloc(1, sizeof(TbsData)));
    if (!d)
        return EXIT_FAILURE;
    /* framework RNG draw as seed material (time-seeded, replayable) */
    d->seed_material = random64();
    test->data = d;
    return EXIT_SUCCESS;
}

static int tbs_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<TbsData *>(test->data);
    uint64_t round = 0;

    /* per-worker lazy golden build (eigen per-thread discipline) */
    if (!tbs_tlv_ready) {
        std::mt19937_64 rng(d->seed_material ^ (uint64_t)pthread_self());
        uint64_t s = 0, x = 0;
        for (size_t i = 0; i < TBS_TLV_ELEMS; ++i) {
            const uint64_t v = rng();
            tbs_tlv[i] = v;
            s += v;
            x ^= v;
        }
        tbs_golden_sum = s;
        tbs_golden_xor = x;
        tbs_tlv_ready = true;
    }

    TEST_LOOP(test, TBS_LOOP_N) {
        /* high-frequency call/return: every call = one real
         * stp/ldp lr/fp round trip; leaf = TLS read storm */
        for (int c = 0; c < TBS_CALLS; ++c) {
            const uint64_t got = tbs_leaf();
            const uint64_t want = tbs_golden_sum ^ tbs_golden_xor;
            if (got != want) {
                /* verdict field: re-walk the tlv in place — clean
                 * memory + wrong registers = in-flight TLS/ldp
                 * corruption on the call path */
                uint64_t rs = 0, rx = 0;
                for (size_t i = 0; i < TBS_TLV_ELEMS; ++i) {
                    rs += tbs_tlv[i];
                    rx ^= tbs_tlv[i];
                }
                const bool mem_clean = (rs == tbs_golden_sum
                                        && rx == tbs_golden_xor);
                report_fail_msg("%s: TLS call/return miscompare round=%lu "
                                "call=%d got=0x%016lx want=0x%016lx "
                                "tlv re-walk %s — %s",
                                test->id, (unsigned long)round, c,
                                (unsigned long)got, (unsigned long)want,
                                mem_clean ? "CLEAN" : "DIRTY",
                                mem_clean ? "IN-FLIGHT TLS/ldp corruption "
                                            "(memory clean, registers wrong)"
                                          : "store/memory-path corruption");
                return EXIT_FAILURE;
            }
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int tbs_cleanup(struct test *test)
{
    auto *d = static_cast<TbsData *>(test->data);
    if (d)
        free(d);
    return EXIT_SUCCESS;
}

DECLARE_TEST(tls_branch_stress, "pure-C++ TLS + control-flow call/return stress (0203 deep-analysis discriminator arm 4/4): the six-SIGSEGV victim load was the TLS name-plate read (full-value replacement garbage) and the 11-07 panic victim was the ret_to_user context restore (lr/sp zeroed) — this arm pins both faces in user space: high-frequency noinline calls (a real stp/ldp lr/fp save/restore per call, the userland twin of the context-restore face) whose leaf densely reads a thread_local array (compiler-materialized tpidr_el0 base + a burst of TLS-offset loads); per-worker lazy golden (eigen per-thread discipline: init stores seed material only, each worker derives its own tlv + expectation from the same source), dual-evidence verify (sum+xor goldens + golden-copy memcmp verdict field: clean = in-flight, dirty = store path — the hit1 ambiguity automated); framework RNG; distinct from tls_neon_flood (NEON density axis, no call/return) and trampoline_flood (kernel-side); ZERO asm, ZERO NEON")
    .test_init = tbs_init,
    .test_run = tbs_run,
    .test_cleanup = tbs_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
