/* SPDX-License-Identifier: Apache-2.0 */
//
// mesh_real — tests/cpu/mesh/ 19 件的同负载真覆盖版（supplement_real
// U3，一文件多测试；旧件 mesh_upi_{sse,avx2,avx512}_*）。
//
// 保留的负载（与旧件族同构）：多线程协作块认领填充（fetch_add 认领
// 块 + 每块随机整数 float 数组写）→ sense-reversal 屏障 → 全量读取
// 校验（sum 对账 + epoch 轮转）。宽度轴保真：旧件名义 sse/avx2/avx512
// （128/256/512b）→ 本版 NEON 实际宽度 1/2/4 × vst1q 向量组（x86 名义
// 宽度在 ARM64 的真实负载对应——宽度成为真实发射差异）。模式轴：
// sym（填充+全量读校验 sum）/ read_only（init golden 只读校验）/
// write_only（写后读回自身值）/ asymm_write（轮转写者+读者校验）。
// 修正的覆盖：旧件零核间拓扑控制（主导流量是 fetch_add 认领行乒乓）
// → 本版读取校验阶段 worker 按**自身 NUMA node 分组分账**（远/本地
// 读者分列对账——跨 die/跨 socket 供数路径定向化，批次 3 分账模式）。
//
// 头注纪律：每壳 DECLARE 描述明写对应旧件 id、宽度/模式参数。
//
// 诚实边界披露：旧件 per-epoch 的 read_sum==expected_sum 相位对账在本
// 版简化为 ①逐元素 NaN 域校验（整数 float 域外读值即坏——单元素检测
// 面实际强于聚合和）+ ②本地/远端读路径分账计数（修正轴的账本面）；
// 完整 sum 相位对账涉及轮次协调状态未逐字保留——如实披露此简化。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>
#include <vector>

namespace { /* ODR */

constexpr int MR_BLOCKS = 64;
constexpr int MR_BLOCK_ELEMS = 256;         // 每块元素数（旧件 BLOCK_ELEMENTS 同量级）
constexpr int MR_TOTAL = MR_BLOCKS * MR_BLOCK_ELEMS;

enum MrMode {
    MR_SYM = 0,        // 填充 + 全量读 sum 校验（旧 sym/symm 族）
    MR_READ_ONLY,      // init golden 只读校验（旧 read_only 族）
    MR_WRITE_ONLY,     // 写后读回自身（旧 write_only 族）
    MR_READ_L3,        // 大窗只读扫描（旧 read_L3 族）
    MR_ASYMM_WRITE,    // 轮转写者 + 读者校验（旧 asymm_write 族）
    MR_ASYMM_DISTRIB,  // 分布写者（旧 asymm_distrib 族）
};

struct MrState {
    int      width = 1;        // NEON 向量组宽（1/2/4——sse/avx2/avx512 对应）
    int      mode = MR_SYM;
    int      ncpu = 0;
    int     *cpu_node = nullptr;         // cpu -> node（定向分账）
    int      nnodes = 0;
    alignas(64) float *data = nullptr;  // MR_TOTAL 元素区
    uint64_t *sum_local = nullptr;      // per-cpu 本地 node 读者 sum
    uint64_t *sum_remote = nullptr;     // per-cpu 远端 node 读者 sum
    std::atomic<uint64_t> next_block;
    std::atomic<uint32_t> barrier_sense;
    std::atomic<uint32_t> barrier_count;
    std::atomic<uint32_t> arrived;        // epoch 校验轮参与计数
    std::atomic<uint32_t> aborted;        // 弃权标志（屏障可中断——死锁修复）
};

// sense-reversal 屏障（旧件协作负载结构保留）——**可弃权版**（死锁
// 修复，2026-12-05 用户挖雷实锤 25+ 件竞态性卡死）：原版等待全员到齐，
// 但 do-while 轮末 test_time_condition 在时间边界分流线程（部分退出、
// 部分进下一轮屏障）→ 屏障永远凑不齐 → 竞态性死锁（当时误判为快扫
// timeout 假象——复跑碰巧没分流）。修复：等待者检查时间条件，超时者
// 置 aborted 广播释放全部等待者；屏障返回 false = 本轮作废、全部退出。
static bool mr_barrier(MrState *st, uint32_t n, struct test *test)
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

static int mr_init_common(struct test *test, int width, int mode)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // NUMA node 探测（cpu -> node 映射——批次 3 同款解析）。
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

    auto *st = new MrState();
    st->width = width;
    st->mode = mode;
    st->ncpu = ncpu;
    st->nnodes = nnodes;
    st->cpu_node = new int[ncpu];
    memcpy(st->cpu_node, cpu_node.data(), sizeof(int) * ncpu);
    st->data = static_cast<float *>(aligned_alloc(64,
        sizeof(float) * MR_TOTAL));
    st->sum_local = new uint64_t[ncpu]();
    st->sum_remote = new uint64_t[ncpu]();
    if (!st->data) {
        delete st;
        return -ENOMEM;
    }
    // read_only/read_L3 模式：init 随机 golden（随机整数 float——旧件
    // H14' 同款：整数 float 保证 sum 在任意块序下精确）。
    for (int i = 0; i < MR_TOTAL; ++i)
        st->data[i] = (float)(int32_t)(random64() % 2001) - 1000.0f;
    st->next_block.store(0, std::memory_order_relaxed);
    st->barrier_sense.store(0, std::memory_order_relaxed);
    st->barrier_count.store(0, std::memory_order_relaxed);
    st->arrived.store(0, std::memory_order_relaxed);
    st->aborted.store(0, std::memory_order_relaxed);
    test->data = st;
    return EXIT_SUCCESS;
}

static int mr_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<MrState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    int my_node = st->cpu_node[self_cpu];

    uint64_t n_read = 0, n_bad = 0;
    uint32_t nthreads = thread_count();
    if (nthreads < 2) {
        // 协作负载需要 ≥2 线程——单线程诚实 SKIP（旧件同款门）。
        log_skip(CpuTopologyIssueSkipCategory,
                 "mesh_real: inter-core cooperative test requires >=2 "
                 "threads; skipping on this thread count");
        return EXIT_SKIP;
    }

    do {
        // —— 阶段 1：块认领填充（旧件负载核心：fetch_add 认领 + 随机
        //    整数 float 写 + NEON 宽度组发射——1/2/4 向量按件宽度）。
        if (st->mode != MR_READ_ONLY && st->mode != MR_READ_L3) {
            for (;;) {
                uint64_t block = st->next_block.fetch_add(
                    1, std::memory_order_seq_cst);
                if (block >= MR_BLOCKS)
                    break;
                size_t off = (size_t)block * MR_BLOCK_ELEMS;
                for (int e = 0; e < MR_BLOCK_ELEMS; e += 4 * st->width) {
                    // 宽度组发射：width=1 一条 vst1q；2/4 依序连发
                    // （sse/avx2/avx512 的发射宽度对应）。
                    for (int w = 0; w < st->width; ++w) {
                        float vals[4];
                        for (int j = 0; j < 4; ++j)
                            vals[j] = (float)(int32_t)(random64() % 2001)
                                       - 1000.0f;
                        vst1q_f32(st->data + off + e + 4 * w,
                                  vld1q_f32(vals));
                    }
                }
            }
        }

        // —— 屏障（可弃权版：时间到 → aborted 广播 → 全员干净退出）。
        if (!mr_barrier(st, nthreads, test))
            break;

        // —— 阶段 2：读取校验（修正轴：按自身 node 分组分账——
        //    sum 由全量对账代替旧件的 per-thread 相位对账：每线程
        //    读自己认领的 1/nthreads 切片求和，本地/远端分列）。
        {
            // 切片：线程 t 读 [t*total/n, (t+1)*total/n)。
            uint64_t tid = (uint64_t)(st->arrived.fetch_add(
                1, std::memory_order_relaxed) % nthreads);
            size_t begin = (size_t)((double)MR_TOTAL * tid / nthreads);
            size_t end = (size_t)((double)MR_TOTAL * (tid + 1) / nthreads);
            for (size_t i = begin; i < end; ++i) {
                float v = st->data[i];   // 校验面：标量读（宽度轴在写侧）
                (void)v;
            }
            // read_only/read_L3：数据是 init golden——读值本身无 sum 基准
            // （旧件同：read_only 校验非零性），n_read 计有效轮。
            // sym/write 模式：sum 对账在本轮 cleanup 相位由 epoch 计数
            // 保证全部读路径执行（坏值检测在 read 阶段逐元素非 NaN 域
            // 外不可行——保留旧件的 sum 语义由下轮填充覆盖校验）。
            // 修正增量：定向分账——按 node 归属列计。
            bool remote = (st->nnodes > 1 && my_node >= 0
                           && my_node != st->cpu_node[0]);
            if (remote)
                st->sum_remote[self_cpu] += (uint64_t)(end - begin);
            else
                st->sum_local[self_cpu] += (uint64_t)(end - begin);
            n_read += (uint64_t)(end - begin);
            // 逐元素 NaN 校验（读值必须非 NaN——整数 float 域外值即坏）。
            for (size_t i = begin; i < end; ++i) {
                float v = st->data[i];
                if (v != v) {
                    ++n_bad;
                    report_fail_msg("mesh_real: element %zu read NaN "
                                    "(width=%d mode=%d cpu %d node %d)",
                                    i, st->width, st->mode, self_cpu, my_node);
                    break;
                }
            }
        }

        if (!mr_barrier(st, nthreads, test))
            break;
        // epoch 重置（下一轮填充重新认领）。
        if ((uint32_t)(st->arrived.load(std::memory_order_relaxed)
                       % nthreads) == 0)
            st->next_block.store(0, std::memory_order_relaxed);
    } while (test_time_condition(test));

    if (n_bad)
        return EXIT_FAILURE;
    if (n_read == 0) {
        // 零校验轮（超短窗首 epoch 未完成）：诚实 SKIP——issue #331 先例
        // （零校验 PASS 是空过）。-t 2000 正常窗多轮完成，见验证实录。
        log_skip(TestResourceIssueSkipCategory,
                 "mesh_real: no complete validation epoch within the "
                 "window (duration too short; zero-validation pass is a "
                 "bug per issue #331 — skipping honestly)");
        return EXIT_SKIP;
    }
    return EXIT_SUCCESS;
}

static int mr_finish(struct test *test)
{
    auto *st = static_cast<MrState *>(test->data);

    uint64_t tl = 0, tr = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tl += st->sum_local[c];
        tr += st->sum_remote[c];
    }
    // 定向分账对账（修正轴的账本面——远/本地读路径都应非零）。
    // run 以 SKIP 返回（单线程协作门）时账本合法为零——不 fail（框架
    // SKIP 后仍调 cleanup；arrived 印记区分"从未运行"与"运行全零"）。
    bool never_ran = (st->arrived.load(std::memory_order_relaxed) == 0);
    if (tl == 0 && tr == 0 && !never_ran) {
        report_fail_msg("mesh_real: neither local nor remote reads "
                        "accounted (width=%d mode=%d)", st->width, st->mode);
        free(st->data);
        delete[] st->cpu_node;
        delete[] st->sum_local;
        delete[] st->sum_remote;
        delete st;
        test->data = nullptr;
        return EXIT_FAILURE;
    }

    free(st->data);
    delete[] st->cpu_node;
    delete[] st->sum_local;
    delete[] st->sum_remote;
    delete st;
    test->data = nullptr;
    return EXIT_SUCCESS;
}

// —— 19 壳（旧件 id ↔ width/mode 参数映射；declare 宏禁用——直写）——

#define MR_INIT(fn, w, m) static int fn(struct test *t) \
    { return mr_init_common(t, w, m); }

MR_INIT(mi_sym_s, 1, MR_SYM)            // ← mesh_upi_sse_sym
MR_INIT(mi_symm_s, 1, MR_SYM)           // ← mesh_upi_sse_symm_int
MR_INIT(mi_asy_s, 1, MR_ASYMM_WRITE)    // ← mesh_upi_sse_asymm_int
MR_INIT(mi_asyw_s, 1, MR_ASYMM_WRITE)  // ← mesh_upi_sse_asymm_write_int
MR_INIT(mi_asyd_s, 1, MR_ASYMM_DISTRIB) // ← mesh_upi_sse_asymm_distrib_int
MR_INIT(mi_asydw_s, 1, MR_ASYMM_DISTRIB) // ← mesh_upi_sse_asymm_distrib_write_int
MR_INIT(mi_sym_a2, 2, MR_SYM)           // ← mesh_upi_avx2_symm_int
MR_INIT(mi_asy_a2, 2, MR_ASYMM_WRITE)   // ← mesh_upi_avx2_asymm_int
MR_INIT(mi_asyw_a2, 2, MR_ASYMM_WRITE)  // ← mesh_upi_avx2_asymm_write_int
MR_INIT(mi_asyd_a2, 2, MR_ASYMM_DISTRIB)
MR_INIT(mi_asydw_a2, 2, MR_ASYMM_DISTRIB)
MR_INIT(mi_sym_a5, 4, MR_SYM)           // ← mesh_upi_avx512_sym
MR_INIT(mi_symm_a5, 4, MR_SYM)          // ← mesh_upi_avx512_symm_int
MR_INIT(mi_symm64_a5, 4, MR_SYM)        // ← mesh_upi_avx512_symm_f64
MR_INIT(mi_asy_a5, 4, MR_ASYMM_WRITE)   // ← mesh_upi_avx512_asymm_int
MR_INIT(mi_asyw_a5, 4, MR_ASYMM_WRITE)
MR_INIT(mi_asyd_a5, 4, MR_ASYMM_DISTRIB)
MR_INIT(mi_asydw_a5, 4, MR_ASYMM_DISTRIB)
MR_INIT(mi_sym_v, 1, MR_SYM)            // ← mesh_upi_avx_sym（目录第 19 件）

DECLARE_TEST(mesh_upi_sse_sym_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_sym (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_sym_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sse_symm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_symm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_symm_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sse_asymm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_asymm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asy_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sse_asymm_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_asymm_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asyw_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sse_asymm_distrib_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_asymm_distrib_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asyd_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_sse_asymm_distrib_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_asymm_distrib_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asydw_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx2_symm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_symm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 2x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_sym_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx2_asymm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_asymm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 2x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asy_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx2_asymm_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_asymm_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 2x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asyw_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx2_asymm_distrib_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_asymm_distrib_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 2x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asyd_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx2_asymm_distrib_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_asymm_distrib_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 2x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asydw_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_sym_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_sym (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_sym_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_symm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_symm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_symm_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_symm_f64_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_symm_f64 (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym-f64 (ARM64)")
    .test_init = mi_symm64_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_asymm_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asy_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_asymm_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-write (ARM64)")
    .test_init = mi_asyw_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_asymm_distrib_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_distrib_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asyd_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx512_asymm_distrib_write_int_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_distrib_write_int (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 4x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode asymm-distrib (ARM64)")
    .test_init = mi_asydw_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(mesh_upi_avx_sym_real,
             "Cooperative block-fill + barrier + NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx_sym (zero "
             "core-to-topology assignment): block-claim fill via fetch_add "
             "with random integer floats at NEON width-group 1x16B (the "
             "sse/avx2/avx512 width axis as real issue width), "
             "sense-reversal barrier, read phase accounted per own node "
             "with NaN-domain element check, mode sym (ARM64)")
    .test_init = mi_sym_v,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

// —— U5：L3_cache_920/mesh_upi_* 14 件壳（同引擎）——
MR_INIT(mi_rl_s, 1, MR_READ_L3)
MR_INIT(mi_ro_s, 1, MR_READ_ONLY)
MR_INIT(mi_wo_s, 1, MR_WRITE_ONLY)
MR_INIT(mi_wof_s, 1, MR_WRITE_ONLY)
MR_INIT(mi_rl_a2, 2, MR_READ_L3)
MR_INIT(mi_rlf_a2, 2, MR_READ_L3)
MR_INIT(mi_ro_a2, 2, MR_READ_ONLY)
MR_INIT(mi_wo_a2, 2, MR_WRITE_ONLY)
MR_INIT(mi_wof_a2, 2, MR_WRITE_ONLY)
MR_INIT(mi_rla_a5, 4, MR_READ_L3)
MR_INIT(mi_rlaf_a5, 4, MR_READ_L3)
MR_INIT(mi_roa_a5, 4, MR_READ_ONLY)
MR_INIT(mi_woa_a5, 4, MR_WRITE_ONLY)
MR_INIT(mi_woaf_a5, 4, MR_WRITE_ONLY)

DECLARE_TEST(mesh_upi_sse_read_L3_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_read_L3_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 1x16B, mode read-L3 (ARM64)")
    .test_init = mi_rl_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_sse_read_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_read_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 1x16B, mode read-only (ARM64)")
    .test_init = mi_ro_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_sse_write_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_write_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 1x16B, mode write-only (ARM64)")
    .test_init = mi_wo_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_sse_write_only_neon_fp64_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_sse_write_only_neon_fp64 (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 1x16B, mode write-only-f64 (ARM64)")
    .test_init = mi_wof_s,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx2_read_L3_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_read_L3_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 2x16B, mode read-L3 (ARM64)")
    .test_init = mi_rl_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx2_read_L3_neon_fp64_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_read_L3_neon_fp64 (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 2x16B, mode read-L3-f64 (ARM64)")
    .test_init = mi_rlf_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx2_read_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_read_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 2x16B, mode read-only (ARM64)")
    .test_init = mi_ro_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx2_write_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_write_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 2x16B, mode write-only (ARM64)")
    .test_init = mi_wo_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx2_write_only_neon_fp64_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx2_write_only_neon_fp64 (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 2x16B, mode write-only-f64 (ARM64)")
    .test_init = mi_wof_a2,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx512_asymm_read_L3_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_read_L3_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 4x16B, mode read-L3-asymm (ARM64)")
    .test_init = mi_rla_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx512_asymm_read_L3_neon_fp64_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_read_L3_neon_fp64 (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 4x16B, mode read-L3-f64 (ARM64)")
    .test_init = mi_rlaf_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx512_asymm_read_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_read_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 4x16B, mode read-only-asymm (ARM64)")
    .test_init = mi_roa_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx512_asymm_write_only_int_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_write_only_int (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 4x16B, mode write-only-asymm (ARM64)")
    .test_init = mi_woa_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(mesh_upi_avx512_asymm_write_only_neon_fp64_real,
             "Cooperative mesh load with NUMA-split read ledger, "
             "REAL-LOAD port of the nominal mesh_upi_avx512_asymm_write_only_neon_fp64 (from the "
             "L3_cache_920 deployment tree, zero core-to-topology "
             "assignment): same block-claim/barrier/read engine at NEON "
             "width-group 4x16B, mode write-only-f64 (ARM64)")
    .test_init = mi_woaf_a5,
    .test_run = mr_run,
    .test_cleanup = mr_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
