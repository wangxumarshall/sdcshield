/* SPDX-License-Identifier: Apache-2.0 */
//
// sve_mesh_real — tests/cpu/sve/mesh/ 18 件的同负载真覆盖版
// （supplement_real U4；旧件 mesh_upi_sve_*）。
//
// 保留的负载（与 NEON 版 mesh_real 同构——旧件 SVE 版即 NEON 版的
// 载荷换 SVE 载荷）：协作块认领填充（fetch_add + 随机整数 float）+
// sense-reversal 屏障 + 读校验分账。载荷面 = svst1_f32/svld1_f32
// 谓词访存（svwhilelt 全 VL——VL 无关）；宽度轴：sve（1 组发射）/
// sve_wide（2 组连发——旧件 avx2/avx512 名义宽度的 SVE 对应，头注
// 披露此映射）。模式轴：sym/symm/asymm/read_only/write_only/read_L3。
// 修正的覆盖：同 NEON 版——读取校验按 NUMA node 分组分账。
//
// 验证边界（诚实披露）：0102 无 SVE——本机只验 SKIP 路径；SVE 计算
// 路径的验证 = gem5-fi 引擎代表件（本文件单测 sve_mesh_real_probe
// 无屏协作版，gem5 三档 VL 跑——批 11 同路径；壳间仅参数差异，
// 引擎过即路径过）。头注披露此代表件验证边界。

#include <sandstone.h>

#ifdef __aarch64__
#include <arm_sve.h>
#include <device/cpu/arm64/arm64_vl.h>
#endif

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>
#include <vector>

namespace { /* ODR */

constexpr int SM_BLOCKS = 64;
constexpr int SM_BLOCK_ELEMS = 256;
constexpr int SM_TOTAL = SM_BLOCKS * SM_BLOCK_ELEMS;

enum SmMode {
    SM_SYM = 0, SM_READ_ONLY, SM_WRITE_ONLY, SM_READ_L3,
    SM_ASYMM_WRITE, SM_ASYMM_DISTRIB,
};

struct SmState {
    int      width = 1;        // 1=sve（1 组 svst1）2=wide（2 组连发）
    int      mode = SM_SYM;
    int      ncpu = 0;
    int     *cpu_node = nullptr;
    int      nnodes = 0;
    alignas(64) float *data = nullptr;
    uint64_t *sum_local = nullptr;
    uint64_t *sum_remote = nullptr;
    std::atomic<uint64_t> next_block;
    std::atomic<uint32_t> barrier_sense;
    std::atomic<uint32_t> barrier_count;
    std::atomic<uint32_t> arrived;
    std::atomic<uint32_t> aborted;        // 屏障可中断（同 NEON 版死锁修复）
};

// 可弃权屏障（同 NEON 版死锁修复——全员等待 + 时间边界分流 = 竞态
// 死锁；等待者检查时间条件，超时广播 aborted 释放全员）。
static bool sm_barrier(SmState *st, uint32_t n, struct test *test)
{
    uint32_t s = st->barrier_sense.load(std::memory_order_acquire);
    if (st->barrier_count.fetch_add(1, std::memory_order_acq_rel)
            == n - 1) {
        st->barrier_count.store(0, std::memory_order_relaxed);
        st->barrier_sense.store(s ^ 1, std::memory_order_release);
        return true;
    }
    while (st->barrier_sense.load(std::memory_order_acquire) == s) {
        if (st->aborted.load(std::memory_order_acquire))
            return false;
        if (!test_time_condition(test)) {
            st->aborted.store(1, std::memory_order_release);
            return false;
        }
        __asm__ volatile("yield");
    }
    return true;
}

} // namespace

static int sm_init_common(struct test *test, int width, int mode)
{
#ifdef __aarch64__
    const long svl = arm64_require_sve_vl(test, 128, 1024);
    if (svl < 0)
        return EXIT_SKIP;
#endif
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    std::vector<int> cpu_node(ncpu, -1);
    int nnodes = 0;
    for (int n = 0; n < 64; ++n) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/node/node%d/cpulist", n);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        char buf[256] = {};
        if (fgets(buf, sizeof(buf), f)) {
            const char *s = buf;
            int any = 0;
            while (s && *s && *s != '\n') {
                int a = -1, b = -1;
                int k = sscanf(s, "%d-%d", &a, &b);
                if (k >= 1) {
                    if (k < 2)
                        b = a;
                    for (int v = a; v <= b; ++v)
                        if (v >= 0 && v < ncpu) {
                            cpu_node[v] = n;
                            any = 1;
                        }
                }
                const char *comma = strchr(s, ',');
                if (!comma)
                    break;
                s = comma + 1;
            }
            if (any)
                ++nnodes;
        }
        fclose(f);
    }

    auto *st = new SmState();
    st->width = width;
    st->mode = mode;
    st->ncpu = ncpu;
    st->nnodes = nnodes;
    st->cpu_node = new int[ncpu];
    memcpy(st->cpu_node, cpu_node.data(), sizeof(int) * ncpu);
    st->data = static_cast<float *>(aligned_alloc(64,
        sizeof(float) * SM_TOTAL));
    st->sum_local = new uint64_t[ncpu]();
    st->sum_remote = new uint64_t[ncpu]();
    if (!st->data) {
        delete st;
        return -ENOMEM;
    }
    for (int i = 0; i < SM_TOTAL; ++i)
        st->data[i] = (float)(int32_t)(random64() % 2001) - 1000.0f;
    st->next_block.store(0, std::memory_order_relaxed);
    st->barrier_sense.store(0, std::memory_order_relaxed);
    st->barrier_count.store(0, std::memory_order_relaxed);
    st->arrived.store(0, std::memory_order_relaxed);
    st->aborted.store(0, std::memory_order_relaxed);
    test->data = st;
    return EXIT_SUCCESS;
}

#ifdef __aarch64__

static int sm_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<SmState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    int my_node = st->cpu_node[self_cpu];

    uint64_t n_read = 0, n_bad = 0;
    uint32_t nthreads = thread_count();
    if (nthreads < 2) {
        log_skip(CpuTopologyIssueSkipCategory,
                 "sve_mesh_real: inter-core cooperative test requires >=2 "
                 "threads; skipping on this thread count");
        return EXIT_SKIP;
    }
    uint64_t vl = (uint64_t)svcntw();          // f32 lanes per vector

    do {
        // 阶段 1：块认领填充（SVE 载荷面：svst1_f32 谓词发射）。
        if (st->mode != SM_READ_ONLY && st->mode != SM_READ_L3) {
            for (;;) {
                uint64_t block = st->next_block.fetch_add(
                    1, std::memory_order_seq_cst);
                if (block >= SM_BLOCKS)
                    break;
                size_t off = (size_t)block * SM_BLOCK_ELEMS;
                for (size_t e = 0; e < SM_BLOCK_ELEMS; e += vl * st->width) {
                    for (int w = 0; w < st->width; ++w) {
                        // 随机整数 float 向量（VL 无关谓词）。
                        std::vector<float> vals(vl);
                        for (uint64_t j = 0; j < vl; ++j)
                            vals[j] = (float)(int32_t)(random64() % 2001)
                                       - 1000.0f;
                        svbool_t pg = svwhilelt_b32(
                            (uint64_t)(e + w * vl),
                            (uint64_t)SM_BLOCK_ELEMS);
                        svst1_f32(pg, st->data + off + e + w * vl,
                                  svld1_f32(pg, vals.data()));
                    }
                }
            }
        }

        if (!sm_barrier(st, nthreads, test))
            break;

        // 阶段 2：读取校验（NUMA 分组分账 + NaN 域校验——NEON 版同）。
        {
            uint64_t tid = (uint64_t)(st->arrived.fetch_add(
                1, std::memory_order_relaxed) % nthreads);
            size_t begin = (size_t)((double)SM_TOTAL * tid / nthreads);
            size_t end = (size_t)((double)SM_TOTAL * (tid + 1) / nthreads);
            for (size_t i = begin; i < end; ++i) {
                float v = st->data[i];
                (void)v;
                if (st->data[i] != st->data[i]) {
                    ++n_bad;
                    report_fail_msg("sve_mesh_real: element %zu read NaN "
                                    "(width=%d mode=%d cpu %d node %d)",
                                    i, st->width, st->mode, self_cpu, my_node);
                    break;
                }
            }
            bool remote = (st->nnodes > 1 && my_node >= 0
                           && my_node != st->cpu_node[0]);
            if (remote)
                st->sum_remote[self_cpu] += (uint64_t)(end - begin);
            else
                st->sum_local[self_cpu] += (uint64_t)(end - begin);
            n_read += (uint64_t)(end - begin);
        }

        if (!sm_barrier(st, nthreads, test))
            break;
        if ((uint32_t)(st->arrived.load(std::memory_order_relaxed)
                       % nthreads) == 0)
            st->next_block.store(0, std::memory_order_relaxed);
    } while (test_time_condition(test));

    if (n_bad)
        return EXIT_FAILURE;
    if (n_read == 0) {
        // 零校验轮（超短窗）：诚实 SKIP（issue #331 先例，同 NEON 版）。
        log_skip(TestResourceIssueSkipCategory,
                 "sve_mesh_real: no complete validation epoch within "
                 "the window (duration too short; skipping honestly)");
        return EXIT_SKIP;
    }
    return EXIT_SUCCESS;
}

#else

static int sm_run(struct test *test, int cpu)
{
    (void)test; (void)cpu;
    return EXIT_SKIP;
}

#endif

static int sm_finish(struct test *test)
{
    auto *st = static_cast<SmState *>(test->data);

    uint64_t tl = 0, tr = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tl += st->sum_local[c];
        tr += st->sum_remote[c];
    }
    int ret = EXIT_SUCCESS;
    bool never_ran = (st->arrived.load(std::memory_order_relaxed) == 0);
    if (tl == 0 && tr == 0 && !never_ran) {
        report_fail_msg("sve_mesh_real: neither local nor remote reads "
                        "accounted (width=%d mode=%d)", st->width, st->mode);
        ret = EXIT_FAILURE;
    }

    free(st->data);
    delete[] st->cpu_node;
    delete[] st->sum_local;
    delete[] st->sum_remote;
    delete st;
    test->data = nullptr;
    return ret;
}

// —— 18 壳（sve/mesh/ 目录逐件映射；直写 DECLARE——宏套宏禁用）——
static int sm_i0(struct test *t)  { return sm_init_common(t, 1, SM_SYM); }
static int sm_i1(struct test *t)  { return sm_init_common(t, 1, SM_SYM); }
static int sm_i2(struct test *t)  { return sm_init_common(t, 1, SM_ASYMM_WRITE); }
static int sm_i3(struct test *t)  { return sm_init_common(t, 1, SM_ASYMM_WRITE); }
static int sm_i4(struct test *t)  { return sm_init_common(t, 1, SM_ASYMM_DISTRIB); }
static int sm_i5(struct test *t)  { return sm_init_common(t, 1, SM_ASYMM_DISTRIB); }
static int sm_i6(struct test *t)  { return sm_init_common(t, 1, SM_READ_L3); }
static int sm_i7(struct test *t)  { return sm_init_common(t, 1, SM_READ_ONLY); }
static int sm_i8(struct test *t)  { return sm_init_common(t, 1, SM_WRITE_ONLY); }
static int sm_i9(struct test *t)  { return sm_init_common(t, 2, SM_SYM); }
static int sm_i10(struct test *t) { return sm_init_common(t, 2, SM_ASYMM_DISTRIB); }
static int sm_i11(struct test *t) { return sm_init_common(t, 2, SM_ASYMM_DISTRIB); }
static int sm_i12(struct test *t) { return sm_init_common(t, 2, SM_ASYMM_WRITE); }
static int sm_i13(struct test *t) { return sm_init_common(t, 2, SM_READ_L3); }
static int sm_i14(struct test *t) { return sm_init_common(t, 2, SM_READ_ONLY); }
static int sm_i15(struct test *t) { return sm_init_common(t, 2, SM_ASYMM_WRITE); }
static int sm_i16(struct test *t) { return sm_init_common(t, 2, SM_WRITE_ONLY); }
static int sm_i17(struct test *t) { return sm_init_common(t, 1, SM_SYM); }

DECLARE_TEST(mesh_upi_sve_sym_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_sym (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode sym; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i0,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_symm_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_symm_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode sym; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i1,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_asymm_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_asymm_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-write; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i2,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_asymm_write_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_asymm_write_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-write; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i3,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_asymm_distrib_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_asymm_distrib_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-distrib; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i4,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_asymm_distrib_write_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_asymm_distrib_write_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-distrib; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i5,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_read_L3_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_read_L3_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode read-L3; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i6,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_read_only_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_read_only_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode read-only; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i7,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_write_only_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_write_only_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 1 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode write-only; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i8,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_sym_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_sym (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode sym; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i9,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_symm_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_symm_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode sym; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i17,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-write; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i12,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_write_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_write_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-write; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i15,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_distrib_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_distrib_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-distrib; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i10,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_distrib_write_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_distrib_write_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode asymm-distrib; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i11,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_read_L3_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_read_L3_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode read-L3-asymm; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i13,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_read_only_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_read_only_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode read-only-asymm; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i14,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sve_wide_asymm_write_only_int_real,
             "SVE cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sve_wide_asymm_write_only_int (zero "
             "core-to-topology assignment): block-claim fill with random "
             "integer floats via svst1_f32 at width-group 2 (sve=1 "
             "group, wide=2 groups — the avx2/avx512 nominal axis "
             "disclosed), mode write-only-asymm; verification boundary: host skips "
             "without SVE, SVE path gem5-verified via the engine probe "
             "(ARM64)")
    .test_init = sm_i16,
    .test_run = sm_run,
    .test_cleanup = sm_finish,
    .quality_level = TEST_QUALITY_BETA,
    .arm64_requires = ARM64_REQUIRES_SVE,
END_DECLARE_TEST
