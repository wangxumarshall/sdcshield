/* SPDX-License-Identifier: Apache-2.0 */
//
// spinlock_same_core_real — spinlock_same_core 的同负载真覆盖版
// （supplement_real U1，旧件 tests/cpu/spinlock/spinlock_same_core.cpp）。
//
// 保留的负载（与旧件逐项相同）：单一全局 CAS 自旋锁（compare_exchange_
// weak acquire/release + yield 提示）+ 锁内共享 counter RMW +
// per-thread local_sums 账本，join 后对账 Σlocal == counter。
// 修正的覆盖：旧件声称 "contention among sibling threads in a core"
// 但零绑定零拓扑（且 920 无 SMT）——本版将全部 worker 亲和绑定到
// **同一个 sysfs cluster**（簇 = 920 的同核共享域：共享 L3 数据 bank
// 路径/一致性域），锁行在簇内真乒乓；sched_setaffinity 失败即
// log_skip（绝不静默跑成全局争用冒充簇内争用）。绑定到首 worker
// 所在簇（超额订阅：4 核承载全部 worker——簇内争用最大化）。
//
// 头注纪律：本件与批次 1 spinlock_cluster_contention 的分工——后者是
// "每簇一锁"的新设计（结构化真覆盖），本件是旧件负载的同形态修正版
// （单全局锁 + 真绑定）——两者并存构成簇争用面的负载双视角。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>
#include <vector>

namespace { /* ODR */

struct SscState {
    alignas(64) std::atomic<uint64_t> lock;   // 全局单锁（旧件负载）
    alignas(64) uint64_t counter;             // 锁内共享计数器
    cpu_set_t  bind;                          // 簇掩码（绑定目标）
    int         ncpu = 0;
    uint64_t   *local_sums = nullptr;         // per-cpu 本地账本
    uint64_t   *participated = nullptr;      // 零参与保护（2026-12-06）
};

} // namespace

// 旧件负载逐项保留：CAS 自旋锁（acquire/release + yield）。
static inline void ssc_spin_lock(std::atomic<uint64_t> &lock)
{
    uint64_t expected = 0;
    while (!lock.compare_exchange_weak(expected, 1,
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
}

static int ssc_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 簇探测（sysfs cluster_cpus_list——批次 1 同款解析）。
    cpu_set_t cluster_set;
    CPU_ZERO(&cluster_set);
    int cluster_cpus = 0;
    {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/cluster_cpus_list",
                 sched_getcpu());
        FILE *f = fopen(path, "r");
        if (!f) {
            log_skip(OsNotSupportedSkipCategory,
                     "spinlock_same_core_real: cluster_cpus_list sysfs "
                     "unreadable (to be implemented (placeholder): host "
                     "lacks cluster topology)");
            return EXIT_SKIP;
        }
        char buf[128] = {};
        if (!fgets(buf, sizeof(buf), f)) {
            fclose(f);
            log_skip(OsNotSupportedSkipCategory,
                     "spinlock_same_core_real: cluster_cpus_list empty");
            return EXIT_SKIP;
        }
        fclose(f);
        // 解析 "0-3,8-11"。
        const char *s = buf;
        while (s && *s && *s != '\n') {
            int a = -1, b = -1;
            int n = sscanf(s, "%d-%d", &a, &b);
            if (n >= 1) {
                if (n < 2)
                    b = a;
                for (int v = a; v <= b && v < CPU_SETSIZE; ++v) {
                    CPU_SET(v, &cluster_set);
                    ++cluster_cpus;
                }
            }
            const char *comma = strchr(s, ',');
            if (!comma)
                break;
            s = comma + 1;
        }
    }
    if (cluster_cpus < 2) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_same_core_real: cluster has a single CPU on "
                 "this host (to be implemented (placeholder): no "
                 "intra-cluster sibling face)");
        return EXIT_SKIP;
    }

    // 覆盖修正本体：全部 worker 绑到同一簇（旧件零绑定的假覆盖面）。
    // 绑定自身即可（worker 启动后各自绑同簇——首 worker 簇）。
    // 注意：test_init 在控制线程跑——这里先把掩码存下，run 期绑。
    auto *st = new SscState();
    st->lock.store(0, std::memory_order_relaxed);
    st->counter = 0;
    st->ncpu = ncpu;
    st->local_sums = new uint64_t[ncpu]();
    st->participated = new uint64_t[ncpu]();
    st->bind = cluster_set;
    test->data = st;
    return EXIT_SUCCESS;
}

static int ssc_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<SscState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // 覆盖修正：绑到同簇（超额订阅——簇内 4 核承载全部 worker）。
    if (sched_setaffinity(0, sizeof(st->bind), &st->bind) != 0) {
        log_skip(TestResourceIssueSkipCategory,
                 "spinlock_same_core_real: sched_setaffinity to the "
                 "cluster failed (to be implemented (placeholder): "
                 "cpuset restriction)");
        return EXIT_SKIP;
    }

    // 旧件负载逐项保留：CAS 自旋 + 锁内计数 + 本地账本。
    uint64_t local = 0;
    do {
        ssc_spin_lock(st->lock);
        st->counter += 1;
        st->lock.store(0, std::memory_order_release);
        ++local;
    } while (test_time_condition(test));

    st->local_sums[self_cpu] += local;
    st->participated[self_cpu] = 1;
    return EXIT_SUCCESS;
}

static int ssc_finish(struct test *test)
{
    auto *st = static_cast<SscState *>(test->data);

    uint64_t sum_local = 0;
    for (int c = 0; c < st->ncpu; ++c)
        sum_local += st->local_sums[c];
    uint64_t n_part = 0;
    for (int c = 0; c < st->ncpu; ++c)
        n_part += st->participated[c];
    int ret = EXIT_SUCCESS;
    if (n_part == 0) {
        report_fail_msg("spinlock_same_core_real: ZERO workers participated "
                        "— affinity binding excluded every core (silent "
                        "no-op pass is a bug)");
        ret = EXIT_FAILURE;
    } else if (st->counter != sum_local) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "same-cluster single-lock ledger broken: counter=%llu "
                 "local sum=%llu — lost update / RMW corruption inside "
                 "the cluster-bound lock line",
                 (unsigned long long)st->counter,
                 (unsigned long long)sum_local);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    } else if (sum_local == 0) {
        report_fail_msg("spinlock_same_core_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->local_sums;
    delete[] st->participated;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(spinlock_same_core_real,
             "Same-cluster single-lock contention, REAL-LOAD port of the "
             "nominal spinlock_same_core (whose CAS loop is identical to "
             "spinlock_stress with zero affinity — and 920 has no SMT): "
             "the original single global lock + in-lock counter + "
             "per-thread ledger load is kept verbatim; the coverage fix "
             "binds every worker to ONE sysfs cluster (the 920 "
             "same-core-shared-domain correspondent) via "
             "sched_setaffinity, oversubscribing the cluster so the lock "
             "line truly ping-pongs intra-cluster (ARM64)")
    .test_init = ssc_init,
    .test_run = ssc_run,
    .test_cleanup = ssc_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
