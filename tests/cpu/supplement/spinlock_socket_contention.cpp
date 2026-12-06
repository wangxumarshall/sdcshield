/* SPDX-License-Identifier: Apache-2.0 */
//
// spinlock_socket_contention — 跨域锁争用真覆盖版（supplement 批次 2/11）。
//
// 原假覆盖件：tests/cpu/spinlock/spinlock_cross_socket.cpp —— 声称
// "contention only among threads belonging to different sockets"，代码级
// 审计实锤其热循环与 spinlock_stress 逐字节相同：零亲和、零拓扑过滤、
// (void)cpu——跨 socket 争用面实际零实现（2 socket 物理真实存在）。
//
// 本件真覆盖裁定（计划 Task 2 设计决策）：**配对锁** = 跨域乒乓的最小
// 单位——每把锁只由两个核共享，两核分属不同 sysfs package（0102 实测
// 4 package×48 核，die 粒度；physical_package_id 大数是固件已知怪象，
// 分组以 package_cpus_list 归属为准），锁行在两域间来回弹跳 = 跨域一
// 致性路径的真争用（snoop/互连往返），区别于 spinlock_stress 的全局
// 单锁风暴与批次 1 的簇内锁。框架每核一 worker，配对映射在 init 期由
// sysfs 静态构建，worker 以 sched_getcpu() 查自身锁（形参是线程号非
// cpu 号——批次 1 实录）。
//
// 诚实 SKIP 门：sysfs 拓扑不可读、或 package 数 < 2（单域无跨域面）
// → log_skip（绝不静默退化成同域配对冒充跨域）。
//
// 对账：join 后逐锁 counter == Σ两伙伴 local，报文点名锁号/两核/计数。
// 软竞态三线：同族已验证 CAS 自旋模式 + 段尾单消息对账 + 健康基线全核
// 零误报（G4 实录）。槽位索引空间 = cpu 号（批次 1 全核门教训）。
// fracture 段语义（每段 init→run→cleanup、内层 40 迭代上限）与家族
// 一致，见批次 1 头注与提交记录。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace { /* ODR: per-TU state（spinlock 族同名结构教训） */

struct PairLock {
    alignas(64) std::atomic<uint32_t> lock; // 行首自旋锁
    uint64_t counter;                       // 同行计数器（锁内 RMW）
    uint32_t pad[10];
};

struct ScState {
    PairLock   *locks = nullptr;
    int         nlocks = 0;
    int        *cpu_lock = nullptr;          // cpu -> 锁号（-1=未配对）
    int         ncpu = 0;
    uint64_t   *local_sums = nullptr;        // 每 cpu 本地累计（cpu 索引空间）
    uint64_t   *participated = nullptr;      // 零参与保护（2026-12-06）
    int        *cpu_peer = nullptr;          // cpu -> 伙伴 cpu（报文归因用）
};

} // namespace

static int sc_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 每 cpu 读 topology/package_cpus_list（package 归属键；0102 上
    // physical_package_id 是大数固件怪象，用 cpulist 本身做分组键）。
    std::vector<std::string> pkg_key(ncpu);
    int readable = 0;
    for (int c = 0; c < ncpu; ++c) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/package_cpus_list", c);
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
        pkg_key[c] = buf;
    }

    if (readable == 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_socket_contention: package_cpus_list sysfs unreadable "
                 "(to be implemented (placeholder): host lacks package topology)");
        return EXIT_SKIP;
    }

    // 按 package 键分队列。
    std::vector<std::string> keys;
    std::vector<std::vector<int>> queues;
    std::vector<int> cpu_lock(ncpu, -1);
    std::vector<int> cpu_peer(ncpu, -1);
    for (int c = 0; c < ncpu; ++c) {
        if (pkg_key[c].empty())
            continue;
        unsigned k;
        for (k = 0; k < keys.size(); ++k)
            if (keys[k] == pkg_key[c])
                break;
        if (k == keys.size()) {
            keys.push_back(pkg_key[c]);
            queues.emplace_back();
        }
        queues[k].push_back(c);
    }

    if (keys.size() < 2) {
        log_skip(OsNotSupportedSkipCategory,
                 "spinlock_socket_contention: single package domain on this host "
                 "(to be implemented (placeholder): no cross-domain pair face)");
        return EXIT_SKIP;
    }

    // 跨域配对：轮换相邻 package 队列各取一核组成一把锁，直到队列耗尽。
    const size_t P = queues.size();
    std::vector<size_t> cursor(P, 0);
    int lockno = 0;
    for (;;) {
        size_t k1 = lockno % P;
        size_t k2 = (lockno + 1) % P;
        // 保证两边队列都还有核；耗尽则换下一对
        bool paired = false;
        for (size_t tries = 0; tries < P && !paired; ++tries) {
            k1 = (lockno + tries) % P;
            k2 = (lockno + tries + 1) % P;
            if (k1 != k2 && cursor[k1] < queues[k1].size() &&
                cursor[k2] < queues[k2].size()) {
                int a = queues[k1][cursor[k1]++];
                int b = queues[k2][cursor[k2]++];
                cpu_lock[a] = lockno;
                cpu_lock[b] = lockno;
                cpu_peer[a] = b;
                cpu_peer[b] = a;
                paired = true;
            }
        }
        if (!paired)
            break; // 任意可配对组合耗尽
        ++lockno;
    }

    auto *st = new ScState();
    st->locks = new PairLock[lockno]();
    st->nlocks = lockno;
    st->cpu_lock = new int[ncpu];
    memcpy(st->cpu_lock, cpu_lock.data(), sizeof(int) * ncpu);
    st->cpu_peer = new int[ncpu];
    memcpy(st->cpu_peer, cpu_peer.data(), sizeof(int) * ncpu);
    st->ncpu = ncpu;
    st->local_sums = new uint64_t[ncpu]();
    st->participated = new uint64_t[ncpu]();

    test->data = st;
    return EXIT_SUCCESS;
}

static int sc_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<ScState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu || st->cpu_lock[self_cpu] < 0)
        return EXIT_SUCCESS; // 未配对核（某队列余量单核）不参与

    PairLock &pl = st->locks[st->cpu_lock[self_cpu]];
    uint64_t local = 0;

    do {
        uint32_t expected = 0;
        while (!pl.lock.compare_exchange_weak(expected, 1,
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
        pl.counter += 1;
        pl.lock.store(0, std::memory_order_release);
        ++local;
    } while (test_time_condition(test));

    st->local_sums[self_cpu] += local;
    st->participated[self_cpu] = 1;
    return EXIT_SUCCESS;
}

static int sc_finish(struct test *test)
{
    auto *st = static_cast<ScState *>(test->data);

    // join 后对账：逐锁 counter == Σ两伙伴 local；单消息打包。
    uint64_t g_counter = 0, g_local = 0;
    bool bad = false;
    int bad_lock = -1, bad_a = -1, bad_b = -1;
    uint64_t bad_counter = 0, bad_csum = 0;

    for (int l = 0; l < st->nlocks; ++l) {
        uint64_t csum = 0;
        int a = -1, b = -1;
        for (int c = 0; c < st->ncpu; ++c) {
            if (st->cpu_lock[c] == l) {
                csum += st->local_sums[c];
                if (a < 0)
                    a = c;
                else
                    b = c;
            }
        }
        g_counter += st->locks[l].counter;
        g_local += csum;
        if (st->locks[l].counter != csum && !bad) {
            bad = true;
            bad_lock = l;
            bad_a = a;
            bad_b = b;
            bad_counter = st->locks[l].counter;
            bad_csum = csum;
        }
    }

    uint64_t n_part = 0;
    for (int c = 0; c < st->ncpu; ++c)
        n_part += st->participated[c];
    int ret = EXIT_SUCCESS;
    if (n_part == 0) {
        report_fail_msg("spinlock_socket_contention: ZERO workers "
                        "participated — topology mapping excluded every "
                        "core (silent no-op pass is a bug)");
        ret = EXIT_FAILURE;
    } else
    if (bad || g_counter != g_local) {
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "cross-domain pair lock ledger broken: %s counter=%llu vs "
                 "pair local sum=%llu (lock %d, cpus %d<->%d) [global "
                 "counters=%llu local=%llu] — lost update / RMW corruption in "
                 "the cross-domain lock line",
                 bad ? "pair" : "global", (unsigned long long)bad_counter,
                 (unsigned long long)bad_csum, bad_lock, bad_a, bad_b,
                 (unsigned long long)g_counter, (unsigned long long)g_local);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    }

    delete[] st->locks;
    delete[] st->cpu_lock;
    delete[] st->cpu_peer;
    delete[] st->local_sums;
    delete[] st->participated;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(spinlock_socket_contention,
             "Cross-domain (sysfs package) paired-lock contention (REAL "
             "replacement for the nominal spinlock_cross_socket, whose hot "
             "loop is byte-identical to spinlock_stress with zero topology "
             "work): each lock shared by exactly two cores from different "
             "packages — minimal cross-domain cache-line ping-pong, "
             "per-pair ledger reconciliation after join (ARM64)")
    .test_init = sc_init,
    .test_run = sc_run,
    .test_cleanup = sc_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
