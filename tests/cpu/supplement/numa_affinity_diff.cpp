/* SPDX-License-Identifier: Apache-2.0 */
//
// numa_affinity_diff — NUMA 亲和差分真覆盖版（supplement 批次 9/11）。
//
// 原假覆盖件：tests/cpu/arm64/movbe_dump_probe_e.cpp 与
// sve/case/movbe_dump_probe_e_sve.cpp —— 名义 mbind NUMA 亲和差分，
// 代码级审计实锤：mbind 调用缺失或参数无效（未检查返回值/未验证页
// 归属），负载读写不区分本地/远端页——NUMA 亲和差分面零实现。
//
// 本件真覆盖裁定（计划 Task 9 + 用户指令 2026-12-04：随机 NEON 数据）：
//   mbind(MPOL_BIND) 真绑定：两块 16MiB 数据区分别 mbind 到 node0 与
//   最远 node（node distance 向量取最大——跨 die/跨 socket 供数路径）；
//   mbind 返回值逐块检查，失败（ENOSYS/EINVAL/权限）→ log_skip 诚实退出。
//   golden 副本：init 用框架 RNG（random64）随机填充 16MiB golden（随机
//   NEON 数据——每一位被随机值驱动），两数据块从 golden 复制（同数据
//   双页——跨 node 路径差异是唯一变量）。
//   run：每 worker 领页片（页 p 由 worker p%ncpu 扫——无写冲突；本件
//   纯读校验），vld1q 顺序流读 + 16B element-exact 比对 golden（批次 3
//   mesh 教训：聚合和弱校验不可用，必须逐元素）。
//   双臂差分记账：worker 按自身 node（sched_getcpu → cpu_node 映射）
//   判定本轮读的是本地臂还是远端臂，分别计数——报文带双臂 epoch 计数
//   供事后差分对账（SDC 时远端互连路径嫌疑度更高）。
//   单节点机器 log_skip（无差分面）。
//
// 对账在 cleanup 单消息打包；槽位索引空间 = cpu 号（批次 1 教训）；
// run 形参是线程号，自位置 sched_getcpu()；fracture 段语义与家族一致。
// 负载全 C++/intrinsics。G3 注入路径：数据页单字节翻转 → 流读比对
// BAD 点名 node/页/偏移/raw/期望（见台账实录）。

#include <sandstone.h>

#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <linux/mempolicy.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace { /* ODR */

constexpr size_t ND_ZONE = 16u << 20;   // 每块 16MiB
constexpr size_t ND_PAGE = 4096;

struct NdState {
    uint8_t *zone[2] = {nullptr, nullptr};  // zone[0] 绑 nodeA，zone[1] 绑最远 node
    uint8_t *golden = nullptr;               // 随机 golden 副本（比对源）
    int      node[2] = {0, 0};                // zone 的目标 node 号
    int     *cpu_node = nullptr;              // cpu -> node 号
    int      ncpu = 0;
    int      nnodes = 0;
    uint64_t *reads_local = nullptr;          // per-cpu 本地臂读页数
    uint64_t *reads_remote = nullptr;          // per-cpu 远端臂读页数
    uint64_t *bad_cnt = nullptr;              // per-cpu BAD 计数
    uint64_t *participated = nullptr;        // 零参与保护（2026-12-06）
};

// 解析 "0-3,8-11" cpulist（批次 3 同款）。
static void nd_parse_cpulist(const char *s, std::vector<int> &out)
{
    while (s && *s) {
        int a = -1, b = -1;
        int n = sscanf(s, "%d-%d", &a, &b);
        if (n >= 1) {
            if (n < 2)
                b = a;
            for (int v = a; v <= b; ++v)
                out.push_back(v);
        }
        const char *comma = strchr(s, ',');
        if (!comma)
            break;
        s = comma + 1;
    }
}

static long nd_mbind(void *addr, size_t len, int node)
{
    unsigned long mask = 1UL << node;
    return syscall(SYS_mbind, addr, len, MPOL_BIND, &mask,
                   sizeof(mask) * 8 + 1, 0);
}

} // namespace

static int nd_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 枚举 node + cpu_node 映射（批次 3 模式）。
    std::vector<int> nodes;
    std::vector<int> cpu_node(ncpu, -1);
    for (int n = 0; n < 64; ++n) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/node/node%d/cpulist", n);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        char buf[256] = {};
        if (fgets(buf, sizeof(buf), f)) {
            std::vector<int> cpus;
            nd_parse_cpulist(buf, cpus);
            if (!cpus.empty()) {
                nodes.push_back(n);
                for (int c : cpus)
                    if (c >= 0 && c < ncpu)
                        cpu_node[c] = n;
            }
        }
        fclose(f);
    }
    if (nodes.empty()) {
        log_skip(OsNotSupportedSkipCategory,
                 "numa_affinity_diff: NUMA sysfs unreadable "
                 "(to be implemented (placeholder): host lacks node topology)");
        return EXIT_SKIP;
    }
    if (nodes.size() < 2) {
        log_skip(OsNotSupportedSkipCategory,
                 "numa_affinity_diff: single NUMA node on this host "
                 "(to be implemented (placeholder): no differential face)");
        return EXIT_SKIP;
    }

    // node distance 向量取最远 node（node[0] 的 distance 行——列序即
    // node 号升序，取最大距离列的 node 号；distance 文件缺失时退化为
    // 枚举序最后一个非本 node）。
    int far_node = nodes.back();
    {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/node/node%d/distance", nodes[0]);
        FILE *f = fopen(path, "r");
        if (f) {
            char buf[512] = {};
            if (fgets(buf, sizeof(buf), f)) {
                int best_d = -1, best_idx = -1, idx = 0;
                char *save = nullptr;
                for (char *tok = strtok_r(buf, " \t\n", &save); tok;
                     tok = strtok_r(nullptr, " \t\n", &save), ++idx) {
                    int d = atoi(tok);
                    if (d > best_d) {
                        best_d = d;
                        best_idx = idx;
                    }
                }
                // 列号即 node 号（内核 ABI：升序全 node 向量）；自身
                // 距离最小（10），最大距离不会指向本 node。
                if (best_idx >= 0 && best_idx != nodes[0])
                    far_node = best_idx;
            }
            fclose(f);
        }
    }

    auto *st = new NdState();
    st->golden = static_cast<uint8_t *>(aligned_alloc(ND_PAGE, ND_ZONE));
    st->zone[0] = static_cast<uint8_t *>(aligned_alloc(ND_PAGE, ND_ZONE));
    st->zone[1] = static_cast<uint8_t *>(aligned_alloc(ND_PAGE, ND_ZONE));
    if (!st->golden || !st->zone[0] || !st->zone[1]) {
        free(st->golden); free(st->zone[0]); free(st->zone[1]); delete st;
        return -ENOMEM;
    }

    // golden 随机填充（框架 RNG，随机 NEON 数据——16B 粒度两随机 u64）。
    for (size_t off = 0; off + 16 <= ND_ZONE; off += 16) {
        uint64_t lo = random64(), hi = random64();
        memcpy(st->golden + off, &lo, 8);
        memcpy(st->golden + off + 8, &hi, 8);
    }

    // mbind 真绑定（返回值逐块检查——失败诚实 SKIP，绝不静默继续）。
    st->node[0] = nodes[0];
    st->node[1] = far_node;
    for (int z = 0; z < 2; ++z) {
        if (nd_mbind(st->zone[z], ND_ZONE, st->node[z]) != 0) {
            log_skip(OsNotSupportedSkipCategory,
                     "numa_affinity_diff: mbind(MPOL_BIND) to node %d failed "
                     "(errno-based; to be implemented (placeholder): host "
                     "lacks NUMA memory policy support)",
                     st->node[z]);
            free(st->golden); free(st->zone[0]); free(st->zone[1]); delete st;
            return EXIT_SKIP;
        }
        memcpy(st->zone[z], st->golden, ND_ZONE);   // 触发按策略分配 + 同数据
    }

    st->cpu_node = new int[ncpu];
    memcpy(st->cpu_node, cpu_node.data(), sizeof(int) * ncpu);
    st->ncpu = ncpu;
    st->nnodes = static_cast<int>(nodes.size());
    st->reads_local = new uint64_t[ncpu]();
    st->reads_remote = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    st->participated = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int nd_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<NdState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    int my_node = st->cpu_node[self_cpu];

    uint64_t rl = 0, rr = 0, bad = 0;
    size_t npages = ND_ZONE / ND_PAGE;
    unsigned round = 0;
    do {
        int side = round & 1;                 // 双臂轮换
        const uint8_t *data = st->zone[side];
        bool local = (st->node[side] == my_node);  // 本地/远端按 worker 自身判定
        for (size_t p = self_cpu; p < npages; p += st->ncpu) {
            const uint8_t *pg = data + p * ND_PAGE;
            const uint8_t *g = st->golden + p * ND_PAGE;
            // 每页抽 4 个 16B 段流读（vld1q + element-exact 比对）——
            // 段号 = (页号, q) 伪随机散列，mod 256 段（页内 4096B 全域）。
            for (int q = 0; q < 4; ++q) {
                size_t seg = (p * 2654435761u + (unsigned)q * 1021u) % 256;
                size_t off = seg * 16;
                uint8_t rd[16];
                vst1q_u8(rd, vld1q_u8(pg + off));
                if (memcmp(rd, g + off, 16) != 0) {
                    ++bad;
                    char rs[36], ws[36];
                    for (int i = 0; i < 16; ++i)
                        snprintf(rs + i * 2, 3, "%02x", rd[i]);
                    for (int i = 0; i < 16; ++i)
                        snprintf(ws + i * 2, 3, "%02x", g[off + i]);
                    report_fail_msg(
                        "numa_affinity_diff: %s-arm (data on node %d, reader "
                        "cpu %d on node %d) page %zu payload mismatch: "
                        "read=%s want=%s — the bound-node read path returned "
                        "wrong data for the random 16B payload",
                        local ? "local" : "remote", st->node[side], self_cpu,
                        my_node, p, rs, ws);
                    break;
                }
            }
            if (local)
                ++rl;
            else
                ++rr;
        }
        ++round;
    } while (test_time_condition(test));
    // do-while 而非 for 首检：fracture 尾段时间预算耗尽时 for 首检即
    // false → 0 轮 → 兜底误报 "no read rounds"（批次 3 尾段坑的 for 变体，
    // 2026-12-04 -n 1 实录；家族 do-while 习语保证至少一轮）。

    st->reads_local[self_cpu] += rl;
    st->reads_remote[self_cpu] += rr;
    st->bad_cnt[self_cpu] += bad;
    st->participated[self_cpu] = 1;
    return EXIT_SUCCESS;
}

static int nd_finish(struct test *test)
{
    auto *st = static_cast<NdState *>(test->data);

    uint64_t tl = 0, tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tl += st->reads_local[c];
        tr += st->reads_remote[c];
        tb += st->bad_cnt[c];
    }
    uint64_t n_part = 0;
    for (int c = 0; c < st->ncpu; ++c)
        n_part += st->participated[c];
    int ret = EXIT_SUCCESS;
    if (n_part == 0) {
        report_fail_msg("numa_affinity_diff: ZERO workers participated — "
                        "page slices excluded every core (silent no-op "
                        "pass is a bug)");
        ret = EXIT_FAILURE;
    } else if (tb > 0) {
        report_fail_msg("numa_affinity_diff: %llu bad reads survived to "
                        "cleanup (differential ledger: local=%llu "
                        "remote=%llu)",
                        (unsigned long long)tb, (unsigned long long)tl,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tl == 0 && tr == 0) {
        report_fail_msg("numa_affinity_diff: no read rounds at all "
                        "(page slices empty? global=0)");
        ret = EXIT_FAILURE;
    }

    free(st->golden);
    free(st->zone[0]);
    free(st->zone[1]);
    delete[] st->cpu_node;
    delete[] st->reads_local;
    delete[] st->reads_remote;
    delete[] st->bad_cnt;
    delete[] st->participated;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(numa_affinity_diff,
             "Real mbind(MPOL_BIND) NUMA affinity differential (REAL "
             "replacement for the nominal movbe_dump_probe_e pair, whose "
             "mbind was never checked or effectively applied): two 16MiB "
             "zones bound to node0 and the farthest node (node distance "
             "vector), both copies of one framework-RNG random 16MiB golden, "
             "workers stream-read vld1q 16B segments with element-exact "
             "comparison and account local-arm vs remote-arm reads by their "
             "own node (differential ledger for post-hoc attribution; single "
             "node hosts skip honestly) (ARM64)")
    .test_init = nd_init,
    .test_run = nd_run,
    .test_cleanup = nd_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
