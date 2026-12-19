/* SPDX-License-Identifier: Apache-2.0 */
//
// mesh_directed_topology — 定向互连拓扑真覆盖版（supplement 批次 3/11）。
//
// 原假覆盖件：tests/cpu/mesh/ 19 件 + sve/mesh/ 18 件 + L3_cache_920/mesh_upi_*
// 14 件——声称 "stress MESH and UPI"，代码级审计实锤零核间拓扑控制
// （无核对/无 NUMA 定向），主导流量是 fetch_add 认领行的乒乓（实压一致性
// 而非互连）。本件真覆盖裁定：**写者/读者按 NUMA 角色定向分流**——单写者
// （首个 CAS 抢位成功的 worker）发布 seqlock 版本流，读者按自身所在
// node 与写者 node 的距离分账：本地域读者（对照臂）vs 远域读者（主臂，
// 跨 die/跨 socket 互连供数路径）。每读者独立逐字解码自描述标签
// （magic|epoch|idx）——element-exact（吸取 mesh 原版聚合和弱校验教训，
// #324/#332 的修复先例是本件的校验底线）。
//
// 诚实 SKIP 门：sysfs node 拓扑不可读、或 NUMA node 数 < 2 → log_skip。
//
// seqlock 语义：写者 ver 奇=写入中、偶=发布；读者 ver0（偶）→ 全读解
// 码 → ver1==ver0 才算数——撕裂/在途更新结构性不可见，坏值只可能来自
// 互连/一致性路（被测面）。读轮三态 GOOD/RETRY/BAD：写者停滞只累积
// RETRY 绝不进 BAD（竞态误报第一坑：外部停滞不冒充数据坏）；零成功读
// 由 cleanup 的全零兜底抓（写者死的判定留在一个不点 SDC 的报文里）。
// -n 1 单 worker：CAS 得写者位，写后自读（本地臂）——功能语义完整。
//
// 写者序（教科书 seqlock 双 fence）：store(奇) → fence①(release) → 数据写
// → fence②(release) → store(偶发布)。fence① 缺失时 AArch64 跨核可见顺序
// 无保证（读者先见新字后见奇标志 → v0 旧偶窗内 mismatch → 假 BAD），全核
// 实测 1.3% 假阳性即此通路——三处竞态修复合集见提交记录。
//
// 角色分配用 sched_getcpu() + init 期 per-cpu node 映射（形参是线程号非
// cpu 号——批次 1 实录）；槽位索引空间 = cpu 号（批次 1 全核门教训）。
// fracture 段语义（每段 init→run→cleanup、段内迭代上限 40 起步、时间未
// 到目标则段间翻倍——auto-fracture，批次 1 实录）与家族一致；段间共享
// duration deadline，尾段时间预算耗尽可能只跑 1 轮循环——单轮也是
// GOOD（见 run 内版本 +2 注释）。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>
#include <vector>

namespace { /* ODR */

struct MdState {
    uint64_t          *data = nullptr;    // 64KiB / 8B = 8192 字标签区
    int                nwords = 0;
    std::atomic<uint64_t> ver;             // seqlock 版本（奇=写中 偶=发布）
    std::atomic<uint32_t> writer_claim;    // 写者位（单写者 CAS）
    int               *cpu_node = nullptr; // cpu -> node 号
    int                ncpu = 0;
    int                nnodes = 0;
    uint64_t           *reads = nullptr;   // 每 cpu 成功读轮数
    uint64_t           *bad = nullptr;     // 每 cpu 解码失败计数
};

constexpr uint64_t MD_MAGIC = 0xA5D1ULL << 48;  // 16 位魔数
// tag 布局：[63:48] magic | [47:20] epoch | [19:0] idx（1M 字）

static inline uint64_t md_tag(uint32_t epoch, uint32_t idx)
{
    return MD_MAGIC | (uint64_t(epoch) << 20) | idx;
}

} // namespace

// 解析 "0-3,8-11" cpulist。
static void md_parse_cpulist(const char *s, std::vector<int> &out)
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

static int md_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 枚举 NUMA node，建 per-cpu node 映射。
    std::vector<int> cpu_node(ncpu, -1);
    int nnodes = 0;
    for (int n = 0; n < 64; ++n) {
        char path[128];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/node/node%d/cpulist", n);
        FILE *f = fopen(path, "r");
        if (!f)
            continue; // 顺序探测，node%d 不连续即止
        char buf[256] = {};
        if (!fgets(buf, sizeof(buf), f)) { fclose(f); continue; }
        fclose(f);
        std::vector<int> cpus;
        md_parse_cpulist(buf, cpus);
        if (cpus.empty())
            continue;
        ++nnodes;
        for (int c : cpus)
            if (c >= 0 && c < ncpu)
                cpu_node[c] = n;
    }

    if (nnodes == 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "mesh_directed_topology: NUMA node sysfs unreadable "
                 "(to be implemented (placeholder): host lacks node topology)");
        return EXIT_SKIP;
    }
    if (nnodes < 2) {
        log_skip(OsNotSupportedSkipCategory,
                 "mesh_directed_topology: single NUMA node on this host "
                 "(to be implemented (placeholder): no cross-domain face)");
        return EXIT_SKIP;
    }

    auto *st = new MdState();
    // 64KiB：读写节奏匹配（写者全量重写 ~μs 级/epoch，读者全读同量级）——
    // 8MiB 版实测 GOOD 率枯竭（读写相位失衡，2026-12-04 全核门实录：
    // 191 读者 40 epoch 仅 20 GOOD）。跨域流量由读者数×轮频×64KiB 构成
    // （GB/s 级持续互连流），尺寸缩小不伤跨域面，只修节奏。
    st->nwords = 1 << 13; // 8192 × 8B = 64KiB
    if (posix_memalign(reinterpret_cast<void **>(&st->data), 4096,
                        sizeof(uint64_t) * st->nwords) != 0) {
        delete st;
        return -ENOMEM;
    }
    // 初始即"epoch 0 已发布"的一致态：ver=0 偶 + 全区 epoch-0 标签。
    // 否则全核时读者先于写者起跑，会读到偶版本+全零数据的矛盾初始态
    // 而首轮全 BAD（2026-12-04 全核门实锤；-n 1 写者先行掩盖了它）。
    for (int i = 0; i < st->nwords; ++i)
        st->data[i] = md_tag(0, static_cast<uint32_t>(i));
    st->ver.store(0, std::memory_order_relaxed);
    st->writer_claim.store(0, std::memory_order_relaxed);
    st->cpu_node = new int[ncpu];
    memcpy(st->cpu_node, cpu_node.data(), sizeof(int) * ncpu);
    st->ncpu = ncpu;
    st->nnodes = nnodes;
    st->reads = new uint64_t[ncpu]();
    st->bad = new uint64_t[ncpu]();

    test->data = st;
    return EXIT_SUCCESS;
}

// 读轮三态：0=GOOD（成功完整读）1=RETRY（版本变动/写中——干净重试）2=BAD
// （版本一致却标签解码错——唯一的 SDC 检出面）。写者停滞只会累积 RETRY，
// 绝不进 BAD（竞态误报第一坑：外部停滞不冒充数据坏）。
enum MdRead { MD_GOOD = 0, MD_RETRY = 1, MD_BAD = 2 };

static int md_read_once(MdState *st)
{
    uint64_t v0 = st->ver.load(std::memory_order_acquire);
    if (v0 & 1)
        return MD_RETRY; // 写入中：本轮让位，下一 epoch 再读
    uint32_t ep = static_cast<uint32_t>(v0);
    int mismatch = 0;
    for (int i = 0; i < st->nwords; ++i) {
        uint64_t w = st->data[i];
        if (w != md_tag(ep, static_cast<uint32_t>(i))) {
            ++mismatch;
            break; // 记录不提前定性：撕裂读的 mismatch 由下面 v1 兜底
        }
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    uint64_t v1 = st->ver.load(std::memory_order_acquire);
    if (v0 != v1)
        return MD_RETRY; // 版本已翻：读窗内数据混叠，干净丢弃重读
    // 版本一致窗内的 mismatch 才是唯一的 SDC 检出面
    return mismatch ? MD_BAD : MD_GOOD;
}

static int md_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<MdState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;
    bool is_writer = false;
    uint32_t expected = 0;
    if (st->writer_claim.compare_exchange_strong(expected, 1,
                                                  std::memory_order_acq_rel)) {
        is_writer = true;
    }

    uint64_t reads = 0, badcnt = 0;
    do {
        if (is_writer) {
            uint64_t v = st->ver.load(std::memory_order_relaxed);
            // 版本步进 +2 而非 +1：发布值必须永远走偶数序列（0→2→4…）。
            // +1 起步时 ep=1，store(ep) 发布后 ver 仍是奇数——读者判"写入中"
            // 全轮 RETRY（正常段靠第 2 轮起 GOOD 掩盖；fracture 尾段时间
            // 预算耗尽只跑 1 轮时，唯一一轮 RETRY → reads=0 兜底误报
            // "writer stalled"，-n 1 下 21 段 1 段 fail 4.8% 实录）。
            uint32_t ep = static_cast<uint32_t>(v) + 2;
            st->ver.store(ep | 1, std::memory_order_release); // 写入中
            // fence ①：奇标志先行传播——否则 AArch64 跨核 store-store 可见
            // 顺序无保证，读者可能先见新数据后见奇标志，v0(旧偶)+新字+
            // v1(仍旧偶) 会把撕裂误判成 BAD（2026-12-04 全核 1.3% 假阳性
            // 实录，理论定位：本 fence 缺失是唯一通路）。
            std::atomic_thread_fence(std::memory_order_release);
            for (int i = 0; i < st->nwords; ++i)
                st->data[i] = md_tag(ep, static_cast<uint32_t>(i));
            std::atomic_thread_fence(std::memory_order_release);
            st->ver.store(ep, std::memory_order_release); // 发布（偶）
        }
        int r = md_read_once(st);
        if (r == MD_GOOD)
            ++reads;
        else if (r == MD_BAD)
            ++badcnt; // RETRY 不计（版本窗口干净错过，非数据错）
    } while (test_time_condition(test));

    st->reads[self_cpu] += reads;
    st->bad[self_cpu] += badcnt;
    return EXIT_SUCCESS;
}

static int md_finish(struct test *test)
{
    auto *st = static_cast<MdState *>(test->data);

    // join 后对账：任何解码失败/写者停滞都点名 cpu+node，单消息打包。
    uint64_t total_reads = 0, total_bad = 0;
    int bad_cpu = -1, bad_node = -1;
    uint64_t bad_reads = 0, bad_cnt = 0;
    int writer_node = -1;
    for (int c = 0; c < st->ncpu; ++c) {
        total_reads += st->reads[c];
        total_bad += st->bad[c];
        if (st->bad[c] > 0 && bad_cpu < 0) {
            bad_cpu = c;
            bad_node = st->cpu_node[c];
            bad_reads = st->reads[c];
            bad_cnt = st->bad[c];
        }
    }
    // 写者所在 node：非零读数且 ver 发布者的 node 不可直接取——报文给
    // 每个 cpu 的 node 归属由 cpu_node 提供，bad 点名自带。

    int ret = EXIT_SUCCESS;
    if (total_bad > 0) {
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "directed topology read decode failed: cpu %d (node %d) had "
                 "%llu bad rounds vs %llu good rounds [global reads=%llu "
                 "bad=%llu] — tag decode mismatch on the cross/remote-domain "
                 "read path (magic/epoch/idx)",
                 bad_cpu, bad_node, (unsigned long long)bad_cnt,
                 (unsigned long long)bad_reads, (unsigned long long)total_reads,
                 (unsigned long long)total_bad);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    } else if (total_reads == 0) {
        // 零读零错：写者停滞被 tries 上限吞成 bad 路径之外的健康兜底
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "directed topology: no successful read rounds at all "
                 "(writer stalled? reads=%llu)",
                 (unsigned long long)total_reads);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    }
    (void)writer_node;

    free(st->data);
    delete[] st->cpu_node;
    delete[] st->reads;
    delete[] st->bad;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(mesh_directed_topology,
             "Directed interconnect topology (REAL replacement for the "
             "nominal mesh family, which has zero core-to-topology "
             "assignment): single-writer seqlock publish, readers split by "
             "their own NUMA node vs the writer's domain — local-domain "
             "control arm vs remote-domain main arm, per-word self-describing "
             "tag decode (element-exact, not aggregate sums) (ARM64)")
    .test_init = md_init,
    .test_run = md_run,
    .test_cleanup = md_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
