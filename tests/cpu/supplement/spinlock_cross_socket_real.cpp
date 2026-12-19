/* SPDX-License-Identifier: Apache-2.0 */
//
// spinlock_cross_socket_real — spinlock_cross_socket 的同负载真覆盖版
// （supplement_real U2，旧件 tests/cpu/spinlock/spinlock_cross_socket.cpp）。
//
// 保留的负载（与旧件逐项相同）：全局单 CAS 自旋锁 + 锁内 counter RMW
// + per-thread local_sums 账本对账（旧件热循环与 spinlock_stress 逐字节
// 相同——本版同样保留该负载形态）。
// 修正的覆盖：旧件声称 "contention among threads of different sockets"
// 但零绑定——本版将 worker 对半绑定到两个 sysfs package（两域各自
// setaffinity），全局锁行在域间真乒乓（跨 socket/die 一致性路径）；
// 单 package 机器 log_skip。绑失败即 log_skip 不冒充。
//
// 与批次 2 spinlock_socket_contention 的分工：后者是配对锁新设计
// （每锁两核），本版是旧件全局锁负载的双域绑定修正版。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct ScsState {
    alignas(64) std::atomic<uint64_t> lock;   // 全局单锁（旧件负载）
    alignas(64) uint64_t counter;
    cpu_set_t  pkg[2];                        // 两个 package 掩码
    int        npkg = 0;
    int        ncpu = 0;
    uint64_t  *local_sums = nullptr;
    uint64_t  *participated = nullptr;     // 零参与保护（2026-12-06）
};

} // namespace

static inline void scs_spin_lock(std::atomic<uint64_t> &lock)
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

static void scs_parse_cpulist(char *buf, cpu_set_t *set, int *count)
{
    const char *s = buf;
    while (s && *s && *s != '\n') {
        int a = -1, b = -1;
        int n = sscanf(s, "%d-%d", &a, &b);
        if (n >= 1) {
            if (n < 2)
                b = a;
            for (int v = a; v <= b && v < CPU_SETSIZE; ++v) {
                CPU_SET(v, set);
                ++*count;
            }
        }
        const char *comma = strchr(s, ',');
        if (!comma)
            break;
        s = comma + 1;
    }
}

static int scs_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 两 package 探测（package_cpus_list 原文为键——批次 2 同款；收
    // 两个不同键再按键归组掩码）。
    char key[2][128] = {};
    int npkg = 0;
    for (int c = 0; c < ncpu && npkg < 2; ++c) {
        char path[128], buf[128] = {};
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/package_cpus_list",
                 c);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(buf, sizeof(buf), f)) {
            if (npkg == 0 || strcmp(buf, key[0]) != 0) {
                strcpy(key[npkg], buf);
                ++npkg;
            }
        }
        fclose(f);
    }
    if (npkg < 2) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_cross_socket_real: fewer than two packages on "
                 "this host (to be implemented (placeholder): no "
                 "cross-domain face)");
        return EXIT_SKIP;
    }

    auto *st = new ScsState();
    CPU_ZERO(&st->pkg[0]);
    CPU_ZERO(&st->pkg[1]);
    for (int c = 0; c < ncpu; ++c) {
        char path[128], buf[128] = {};
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/package_cpus_list",
                 c);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(buf, sizeof(buf), f)) {
            int cnt = 0;
            if (strcmp(buf, key[0]) == 0)
                scs_parse_cpulist(buf, &st->pkg[0], &cnt);
            else if (strcmp(buf, key[1]) == 0)
                scs_parse_cpulist(buf, &st->pkg[1], &cnt);
        }
        fclose(f);
    }

    st->npkg = 2;
    st->lock.store(0, std::memory_order_relaxed);
    st->counter = 0;
    st->ncpu = ncpu;
    st->local_sums = new uint64_t[ncpu]();
    st->participated = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int scs_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<ScsState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // 覆盖修正：对半分绑两 package（旧件零绑定的假覆盖面）。
    int pkg = self_cpu & 1;
    if (sched_setaffinity(0, sizeof(st->pkg[pkg]), &st->pkg[pkg]) != 0) {
        log_skip(TestResourceIssueSkipCategory,
                 "spinlock_cross_socket_real: sched_setaffinity to "
                 "package %d failed (to be implemented (placeholder))", pkg);
        return EXIT_SKIP;
    }

    // 旧件负载逐项保留：CAS 自旋 + 锁内计数 + 本地账本。
    uint64_t local = 0;
    do {
        scs_spin_lock(st->lock);
        st->counter += 1;
        st->lock.store(0, std::memory_order_release);
        ++local;
    } while (test_time_condition(test));

    st->local_sums[self_cpu] += local;
    st->participated[self_cpu] = 1;
    return EXIT_SUCCESS;
}

static int scs_finish(struct test *test)
{
    auto *st = static_cast<ScsState *>(test->data);

    uint64_t sum_local = 0;
    for (int c = 0; c < st->ncpu; ++c)
        sum_local += st->local_sums[c];
    uint64_t n_part = 0;
    for (int c = 0; c < st->ncpu; ++c)
        n_part += st->participated[c];
    int ret = EXIT_SUCCESS;
    if (n_part == 0) {
        report_fail_msg("spinlock_cross_socket_real: ZERO workers "
                        "participated — affinity binding excluded every "
                        "core (silent no-op pass is a bug)");
        ret = EXIT_FAILURE;
    } else if (st->counter != sum_local) {
        report_fail_msg("cross-domain single-lock ledger broken: "
                        "counter=%llu local sum=%llu — lost update in the "
                        "cross-package lock line",
                        (unsigned long long)st->counter,
                        (unsigned long long)sum_local);
        ret = EXIT_FAILURE;
    } else if (sum_local == 0) {
        report_fail_msg("spinlock_cross_socket_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    delete[] st->local_sums;
    delete[] st->participated;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(spinlock_cross_socket_real,
             "Cross-package single-lock contention, REAL-LOAD port of the "
             "nominal spinlock_cross_socket (hot loop byte-identical to "
             "spinlock_stress with zero affinity): the original single "
             "global lock + counter + ledger load is kept verbatim; the "
             "coverage fix binds half the workers to one sysfs package "
             "and half to the other, so the lock line truly ping-pongs "
             "across the domain boundary (ARM64)")
    .test_init = scs_init,
    .test_run = scs_run,
    .test_cleanup = scs_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
