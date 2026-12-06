/* SPDX-License-Identifier: Apache-2.0 */
//
// spinlock_cluster_contention — 同簇锁争用真覆盖版（supplement 批次 1/11）。
//
// 原假覆盖件：tests/cpu/spinlock/spinlock_same_core.cpp —— 声称
// "contention only among sibling threads in a core"（同核 SMT 兄弟争用），
// 2026-12-04 代码级审计实锤其热循环与 spinlock_stress 逐字节相同：零亲和
// 绑定、零拓扑过滤、(void)cpu。且 Kunpeng 920（TaiShan v110）无 SMT，
// "同核 SMT 争用"面在 920 上架构不存在——双重不覆盖。
//
// 本件真覆盖裁定（计划 Task 1 设计决策）：920 真实存在的"共享域争用"面
// 是**同 cluster 争用**——每个 CCL 是 4 核簇（共享 L3 数据 bank 路径/
// 一致域），簇内多核抢同一锁缓存行 = 簇内一致域的真乒乓。框架本就每核
// 一个 worker，无需 setaffinity：init 期按 sysfs topology/cluster_cpus_list
// 分组建"每簇一把锁"，同簇 worker 天然同锁争用；簇间互不共享锁（结构
// 对照臂，跨簇零干扰）。计数器与锁同 64B 行——锁行上的丢失更新/RMW
// 损坏由 join 后账本点名（簇号 + 槽位 + 期望/实际）。
//
// 诚实 SKIP 门：sysfs cluster_cpus_list 不可读、或全部簇大小==1（无兄弟
// 面，某些 VM/容器拓扑）→ log_skip（绝不静默跑成全局单锁冒充簇争用）。
//
// 软件竞态三线钉死：只用与 spinlock_stress 同款的已验证原子 CAS 自旋
// 模式（含 1 行 yield 提示 asm——pause hint 无 intrinsic 等价物，同族
// 习语照抄）；全部对账在 cleanup（join 后）单消息打包（report_fail_msg
// 在 cleanup 首调即中止——2026-11-28 银行对教训）；worker 槽位沿用族内
// 槽位索引空间统一为 cpu 号（2026-12-04 全核门实锤：worker 序号空间与
// cpu 空间错位必致账本张冠李戴——单核巧合对齐掩盖了它）；健康基线零误
// 报 = 本件验证门 G4 实录。
//
// 框架段语义（fracture，实测 2026-12-04）：本族 do-while 件默认
// fracture_loop_count==0（automatic）——每"折断段"为 init→run→cleanup
// 完整一轮、内层 40 次迭代上限（先起步 10ms 内完成的段会把上限翻倍），
// 段在 -t 窗口内循环直到时间耗尽；cleanup 每段执行、段内账本自洽。
// 与 spinlock_stress 同形态（其 1889 迭代/5s 为段数实测），压力靠长窗
// 多段积累——占空比核对按段语义解读（G4 user 时间口径不变）。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace { /* ODR: per-TU state（spinlock 族 29 文件同名结构教训） */

struct ClusterCell {
    alignas(64) std::atomic<uint32_t> lock; // 行首自旋锁（CAS 0=free 1=held）
    uint64_t counter;                       // 同行计数器，锁内 RMW（争用面本体）
    uint32_t pad[10];                       // 填满 64B 行
};

struct CcState {
    ClusterCell *cells = nullptr;          // new[]（atomic 不可拷贝，禁 vector）
    int          ncells = 0;
    int         *cpu_cell = nullptr;        // cpu -> cell 下标（-1=未收录）
    std::string *keys = nullptr;            // 每簇 cluster_cpus_list 原文
    int          ncpu = 0;
    uint64_t    *local_sums = nullptr;       // 每 cpu 本地累计（索引空间=cpu 号，
                                             // worker 按 sched_getcpu 写自己格）
    uint64_t    *participated = nullptr;    // 零参与保护（2026-12-06 战役
                                             // 空跑质疑：全员未收录时静默
                                             // pass = 假绿，点名 fail）
};

} // namespace

static int cc_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    std::vector<std::string> listof(ncpu);
    int readable = 0;
    for (int c = 0; c < ncpu; ++c) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/cluster_cpus_list", c);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        char buf[128] = {};
        if (fgets(buf, sizeof(buf), f))
            ++readable;
        fclose(f);
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
            buf[--len] = 0;
        listof[c] = buf;
    }

    if (readable == 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_cluster_contention: cluster_cpus_list sysfs unreadable "
                 "(to be implemented (placeholder): host lacks cluster topology sysfs)");
        return EXIT_SKIP;
    }

    // 分簇：cluster_cpus_list 原文为键（同簇各核列表串必然相同）。
    std::vector<std::string> keys;
    std::vector<int> cpu_cell(ncpu, -1);
    for (int c = 0; c < ncpu; ++c) {
        if (listof[c].empty())
            continue; // 个别核 sysfs 缺失：不参与（对照面纯净）
        unsigned idx;
        for (idx = 0; idx < keys.size(); ++idx)
            if (keys[idx] == listof[c])
                break;
        if (idx == keys.size())
            keys.push_back(listof[c]);
        cpu_cell[c] = static_cast<int>(idx);
    }

    // SKIP 门：全部簇大小==1 => 无同簇争用面（诚实退出）。
    std::vector<int> size(keys.size(), 0);
    for (int c = 0; c < ncpu; ++c)
        if (cpu_cell[c] >= 0)
            ++size[cpu_cell[c]];
    bool any_sibling = false;
    for (size_t i = 0; i < size.size(); ++i)
        if (size[i] > 1) {
            any_sibling = true;
            break;
        }
    if (!any_sibling) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_cluster_contention: every cluster has size 1 on this host "
                 "(to be implemented (placeholder): no intra-cluster sibling cores)");
        return EXIT_SKIP;
    }

    auto *st = new CcState();
    st->cells = new ClusterCell[keys.size()]();
    st->ncells = static_cast<int>(keys.size());
    st->cpu_cell = new int[ncpu];
    memcpy(st->cpu_cell, cpu_cell.data(), sizeof(int) * ncpu);
    st->keys = new std::string[keys.size()];
    for (size_t i = 0; i < keys.size(); ++i)
        st->keys[i] = keys[i];
    st->ncpu = ncpu;
    st->local_sums = new uint64_t[ncpu]();
    st->participated = new uint64_t[ncpu]();

    test->data = st;
    return EXIT_SUCCESS;
}

static int cc_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<CcState *>(test->data);
    /* 归簇用自身真实所在核：run 的形参是线程号（execute_thread 传入），
     * 不是 cpu 号——全核/含 offline 核时映射会重排，sched_getcpu() 是
     * 唯一可靠的自身位置源（vDSO，热路径外一次调用）。 */
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu || st->cpu_cell[self_cpu] < 0)
        return EXIT_SUCCESS; // 未收录核不参与

    ClusterCell &cell = st->cells[st->cpu_cell[self_cpu]];
    uint64_t local = 0;

    do {
        // 已验证自旋模式（spinlock_stress 同款）：CAS acquire 抢锁 ->
        // 锁内同行计数器 RMW -> release 释放。
        uint32_t expected = 0;
        while (!cell.lock.compare_exchange_weak(expected, 1,
                                                 std::memory_order_acquire)) {
            expected = 0;
#if defined(__aarch64__)
            __asm__ volatile("yield");
#elif defined(__x86_64__)
            __asm__ volatile("pause");
#else
            /* no arch-specific pause hint */
#endif
        }
        cell.counter += 1;
        cell.lock.store(0, std::memory_order_release);
        ++local;
    } while (test_time_condition(test));

    st->local_sums[self_cpu] += local;
    st->participated[self_cpu] = 1;
    return EXIT_SUCCESS;
}

static int cc_finish(struct test *test)
{
    auto *st = static_cast<CcState *>(test->data);


    // join 后对账：逐簇 counter == Σlocal（簇内 cpu 槽），全部发现单消息
    // 打包（cleanup 首调 report_fail_msg 即中止，2026-11-28 教训）。
    uint64_t g_counter = 0, g_local = 0;
    bool bad = false;
    int bad_cpus = 0;
    uint64_t bad_counter = 0, bad_local = 0;
    char bad_key[128] = {};

    for (int i = 0; i < st->ncells; ++i) {
        uint64_t csum = 0;
        int cpus = 0;
        for (int c = 0; c < st->ncpu; ++c)
            if (st->cpu_cell[c] == i) {
                csum += st->local_sums[c];
                ++cpus;
            }
        g_counter += st->cells[i].counter;
        g_local += csum;
        if (st->cells[i].counter != csum && !bad) {
            bad = true;
            bad_counter = st->cells[i].counter;
            bad_local = csum;
            bad_cpus = cpus;
            snprintf(bad_key, sizeof(bad_key), "%s", st->keys[i].c_str());
        }
    }

    // 零参与保护（2026-12-06 战役空跑质疑）：全员未收录 = 拓扑映射把
    // 每个 core 都排除（环境异常）——静默 pass 即假绿（规则 6）。
    uint64_t n_part = 0;
    for (int c = 0; c < st->ncpu; ++c)
        n_part += st->participated[c];
    int ret = EXIT_SUCCESS;
    if (n_part == 0) {
        report_fail_msg("spinlock_cluster_contention: ZERO workers "
                        "participated — topology mapping excluded every "
                        "core on this host (silent no-op pass is a bug)");
        ret = EXIT_FAILURE;
    } else if (bad || g_counter != g_local) {
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "cluster lock ledger broken: %s counter=%llu vs per-worker local "
                 "sum=%llu (cluster_cpus_list '%s', %d cpus) [global counters=%llu "
                 "local=%llu] — lost update / RMW corruption inside the contended "
                 "lock line",
                 bad ? "cluster" : "global", (unsigned long long)bad_counter,
                 (unsigned long long)bad_local, bad_key, bad_cpus,
                 (unsigned long long)g_counter, (unsigned long long)g_local);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    }

    delete[] st->cells;
    delete[] st->cpu_cell;
    delete[] st->keys;
    delete[] st->local_sums;
    delete[] st->participated;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(spinlock_cluster_contention,
             "Same-cluster lock contention (REAL replacement for the nominal "
             "spinlock_same_core, whose hot loop is byte-identical to "
             "spinlock_stress with zero topology work — and Kunpeng 920 has no "
             "SMT): one lock per sysfs cluster_cpus_list group, intra-cluster "
             "cores contend on the lock+counter cache line, inter-cluster lock "
             "isolation is the structural control arm, per-cluster ledger "
             "reconciliation after join (ARM64)")
    .test_init = cc_init,
    .test_run = cc_run,
    .test_cleanup = cc_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
