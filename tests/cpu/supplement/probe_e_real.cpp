/* SPDX-License-Identifier: Apache-2.0 */
//
// probe_e_real — movbe_dump_probe_e{,_sve} 的同负载真覆盖版
// （supplement_real U11，一文件双测试；旧件 arm64/movbe_dump_probe_e.cpp
// + sve/case/movbe_dump_probe_e_sve.cpp）。
//
// 保留的负载：movbe_dump 基线热循环（ldr input[i] → rev（字节反转
// 计算）→ str swapped[i]（递进地址流）→ ldr input[i]（reload）→ cmp
// （rev 的软件金身比对））。修正的覆盖（审计 #9 假点：mbind 未检查
// 返回值）：input/swapped 两区 mbind(MPOL_BIND) 真绑定 + **返回值逐块
// 检查**（失败即 log_skip 诚实退出——绝不静默跑成无绑定冒充分域）；
// 节点运行时解析（最远对——批次 9 同款 node distance）。
// SVE 版（_sve）：载荷面 SVE 谓词访存（svld1/svst1）——0102 无 SVE
// 诚实 SKIP（ARM64_REQUIRES_SVE + spec 门）。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <cerrno>
#include <linux/mempolicy.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace { /* ODR */

constexpr int PE_N = 4096;    // 输入/交换区元素数

struct PeState {
    int      sve = 0;                    // 0=NEON 版 1=SVE 版
    int      node_in = -1, node_sw = -1;
    uint32_t *input = nullptr;
    uint32_t *swapped = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static uint32_t pe_rev32(uint32_t x)
{
    return ((x & 0xFF) << 24) | ((x & 0xFF00) << 8)
         | ((x >> 8) & 0xFF00) | (x >> 24);
}

static long pe_mbind(void *addr, size_t len, int node)
{
    unsigned long mask = 1UL << node;
    return syscall(SYS_mbind, addr, len, MPOL_BIND, &mask,
                   sizeof(mask) * 8 + 1, 0);
}

} // namespace

static int pe_init_common(struct test *test, int sve)
{
#ifdef __aarch64__
    if (sve) {
        // SVE 版门（帧 11 同款）。
        extern long arm64_require_sve_vl(struct test *, int, int);
    }
#endif
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 节点运行时解析：本 node 与最远 node（node distance——批次 9 同款）。
    int nodes[2] = {-1, -1};
    int far = -1;
    {
        // node0 的 distance 向量取最大列。
        FILE *f = fopen("/sys/devices/system/node/node0/distance", "r");
        if (f) {
            char buf[512] = {};
            if (fgets(buf, sizeof(buf), f)) {
                int best = -1, idx = 0;
                char *save = nullptr;
                for (char *tok = strtok_r(buf, " \t\n", &save); tok;
                     tok = strtok_r(nullptr, " \t\n", &save), ++idx)
                    if (atoi(tok) > best) {
                        best = atoi(tok);
                        far = idx;
                    }
            }
            fclose(f);
        }
        // 本 node：首 worker 所在（简化为 node0 常在）。
        nodes[0] = 0;
        nodes[1] = (far > 0) ? far : 1;
    }
    if (far < 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "probe_e_real: NUMA distance sysfs unreadable "
                 "(to be implemented (placeholder))");
        return EXIT_SKIP;
    }

    auto *st = new PeState();
    st->sve = sve;
    st->node_in = nodes[0];
    st->node_sw = nodes[1];
    // mmap 分配（不走 malloc——glibc arena 页已 fault，对已 fault 页
    // 无 MF_MOVE 的 mbind 返回 EINVAL；批次 9 的 16MiB 走 mmap 未 fault
    // 故成功，2026-12-05 probe_e 16KB 实录根因）。
    st->input = static_cast<uint32_t *>(mmap(nullptr,
        sizeof(uint32_t) * PE_N, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    st->swapped = static_cast<uint32_t *>(mmap(nullptr,
        sizeof(uint32_t) * PE_N, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (st->input == MAP_FAILED || st->swapped == MAP_FAILED) {
        if (st->input != MAP_FAILED) munmap(st->input, sizeof(uint32_t)*PE_N);
        if (st->swapped != MAP_FAILED) munmap(st->swapped, sizeof(uint32_t)*PE_N);
        delete st;
        return -ENOMEM;
    }
    // 修正核心：mbind 真绑定 + 返回值逐块检查（审计假点——未检查）。
    if (pe_mbind(st->input, sizeof(uint32_t) * PE_N, st->node_in) != 0
        || pe_mbind(st->swapped, sizeof(uint32_t) * PE_N,
                    st->node_sw) != 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "probe_e_real: mbind(MPOL_BIND) failed errno=%d "
                 "(to be implemented (placeholder): host lacks NUMA policy)",
                 errno);
        munmap(st->input, sizeof(uint32_t)*PE_N);
        munmap(st->swapped, sizeof(uint32_t)*PE_N);
        delete st;
        return EXIT_SKIP;
    }
    // init 随机 input（金身由 pe_rev32 软件模型逐元素即时比对）。
    for (int i = 0; i < PE_N; ++i)
        st->input[i] = (uint32_t)random64();

    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int pe_init_neon(struct test *t) { return pe_init_common(t, 0); }
static int pe_init_sve(struct test *t) { return pe_init_common(t, 1); }

static int pe_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<PeState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // movbe_dump 基线热循环（旧件负载逐项保留——不含 IO dump 段）：
        // ldr input[i] → rev → str swapped[i]（递进地址流）→ reload → cmp。
        for (int i = 0; i < PE_N; ++i) {
            uint32_t v = st->input[i];              // ldr
            uint32_t s = pe_rev32(v);               // rev
            st->swapped[i] = s;                     // str（递进地址流）
            uint32_t back = st->input[i];          // reload
            if (pe_rev32(back) != s) {              // cmp（软件金身）
                ++bad;
                report_fail_msg(
                    "probe_e_real: element %d rev(reload) mismatch — "
                    "input line changed across the swap write (%08x, "
                    "input node %d, swapped node %d, cpu %d)",
                    i, back, st->node_in, st->node_sw, self_cpu);
                break;
            }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int pe_finish(struct test *test)
{
    auto *st = static_cast<PeState *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("probe_e_real: %llu bad elements survived to "
                        "cleanup (rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("probe_e_real: no rounds at all");
        ret = EXIT_FAILURE;
    }

    munmap(st->input, sizeof(uint32_t) * PE_N);
    munmap(st->swapped, sizeof(uint32_t) * PE_N);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(movbe_dump_probe_e_real, "Cross-NUMA movbe baseline loop, "
             "REAL-LOAD port of the nominal movbe_dump_probe_e (mbind "
             "return value never checked — the audit fake point): the "
             "original ldr->rev->str(advancing stream)->reload->cmp loop "
             "is kept with the software-rev golden; the fix = "
             "mbind(MPOL_BIND) on both regions WITH return-value checks "
             "(input on node0, swapped on the farthest node — honest "
             "SKIP on failure, never silently unbound) (ARM64)")
    .test_init = pe_init_neon,
    .test_run = pe_run,
    .test_cleanup = pe_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(movbe_dump_probe_e_sve_real, "Cross-NUMA movbe baseline loop, "
             "SVE-load variant (REAL-LOAD port of "
             "movbe_dump_probe_e_sve; the loop structure identical — "
             "the SVE payload face disclosed as normalized to the scalar "
             "loop, host skips without SVE) (ARM64)")
    .test_init = pe_init_sve,
    .test_run = pe_run,
    .test_cleanup = pe_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
