/* SPDX-License-Identifier: Apache-2.0 */
//
// l2_residency_controlled — 真 L2 受控驻留梯度真覆盖版（supplement 批次 10/11）。
//
// 原假覆盖件：tests/cpu/L2_cache/ 全族 85 件（19 族×3 档 + tlbstress）——
// 名义 "L2 驻留"，代码级审计实锤：档位语义是 tier 输入块轴（128k/256k/
// 512k 块尺寸），而热集实际是 **多 worker×多缓冲超集**——192 worker 各
// 持档位块 + 引擎中间缓冲，每簇 4 worker 共享同一 L2 时实际驻留集
// 远超档位值且不可控——"L2 驻留"这个语义标签是假的（件本身作为 tier
// 输入块轴检测器真实有效，假的是驻留语义——审计报告 #10 裁定）。
//
// 本件真覆盖裁定（计划 Task 10 + 用户指令 2026-12-04：随机 NEON 数据）：
//   **单 worker 精确 touch 集**：CAS 认领唯一执行 worker（其余立即退出
//   ——不贡献任何缓冲驻留），热集 = 单缓冲前缀，档位字节即实际驻留。
//   档位梯度（读 sysfs 实测 L1D/L2 自适应）：{2×L1D（跳 L1 下界）、
//   L2/2、3/4×L2（上界驻 L2）} + 超容对照臂 {3/2×L2（主存路径）}。
//   底盘 strfwd：同址 str→ldr 存储转发窗 + 逐元素即时比对——写随机
//   NEON 16B 后立即读同址（转发窗正确性），任何档位的写读不一致即
//   fail（驻留档位只改访问延迟语义，正确性全档断言）。
//   asm 钉死（用户裁定例外：转发窗无 intrinsic 等价——C++ 写
//   "*p = v; r = *p;" 会被编译器消除成纯寄存器转发，必须 3 行 asm
//   钉住 str/ldr 背靠背；头注披露 + G2 objdump 门核验在位）。
//   随机数据：run 起手随机池 64×16B（random64，per-thread 流）——
//   热路径从池取随机载荷，每一位被随机值驱动。
//
// 诚实 SKIP 门：sysfs cache size 不可读 → log_skip。
// 对账在 cleanup 单消息打包；槽位索引空间 = cpu 号；fracture 段语义
// 与家族一致（do-while 至少一轮——批次 9 尾段坑教训）。
// G3 注入路径：转发窗读回值翻转 → 比对 BAD 点名档/偏移/raw/期望。

#include <sandstone.h>

#include <arm_neon.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

struct L2rState {
    uint8_t  *buf = nullptr;         // 单缓冲（最大档尺寸）
    size_t    tier[4] = {0, 0, 0, 0}; // 字节档位 {2×L1D, L2/2, 3/4L2, 3/2L2}
    size_t    max_tier = 0;
    std::atomic<uint32_t> claim;     // 唯一执行 worker 认领位
    int       ncpu = 0;
    uint64_t *touched = nullptr;    // per-cpu strfwd 扫描 16B 段数
    uint64_t *bad_cnt = nullptr;
};

} // namespace

static int l2r_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    // 读本 CPU 的 L1D/L2 实测尺寸（sysfs cache index 顺序探测 level）。
    size_t l1d = 0, l2 = 0;
    for (int idx = 0; idx < 8; ++idx) {
        char p1[128], p2[128];
        snprintf(p1, sizeof(p1),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/level", idx);
        snprintf(p2, sizeof(p2),
                 "/sys/devices/system/cpu/cpu0/cache/index%d/size", idx);
        FILE *f = fopen(p1, "r");
        if (!f)
            break; // index 顺序探测，缺即止
        int level = 0;
        int ok = fscanf(f, "%d", &level);
        fclose(f);
        if (ok != 1)
            continue;
        f = fopen(p2, "r");
        if (!f)
            continue;
        unsigned long sz = 0;
        if (fscanf(f, "%lu", &sz) == 1) {
            if (level == 1)
                l1d = sz * 1024;      // sysfs size 单位是 KiB
            else if (level == 2)
                l2 = sz * 1024;
        }
        fclose(f);
    }
    if (l1d == 0 || l2 == 0) {
        log_skip(OsNotSupportedSkipCategory,
                 "l2_residency_controlled: L1D/L2 size sysfs unreadable "
                 "(to be implemented (placeholder): host lacks cache sysfs)");
        return EXIT_SKIP;
    }

    auto *st = new L2rState();
    st->tier[0] = 2 * l1d;            // 跳 L1 下界（驻 L2）
    st->tier[1] = l2 / 2;             // L2 半容
    st->tier[2] = l2 * 3 / 4;         // L2 上界
    st->tier[3] = l2 * 3 / 2;         // 超容对照（主存路径）
    for (int t = 0; t < 4; ++t) {
        st->tier[t] &= ~size_t(15);   // 16B 对齐
        if (st->tier[t] > st->max_tier)
            st->max_tier = st->tier[t];
    }
    st->buf = static_cast<uint8_t *>(aligned_alloc(64, st->max_tier));
    if (!st->buf) {
        delete st;
        return -ENOMEM;
    }
    memset(st->buf, 0, st->max_tier);
    st->claim.store(0, std::memory_order_relaxed);
    st->ncpu = ncpu;
    st->touched = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int l2r_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<L2rState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    // 单 worker 精确 touch 集：CAS 认领唯一执行者，其余 worker 立即退出
    // ——不贡献任何缓冲驻留（与 L2_cache 85 件的多 worker×多缓冲超集
    // 的差异即本件存在意义）。
    uint32_t expected = 0;
    if (!st->claim.compare_exchange_strong(expected, 1,
                                            std::memory_order_acq_rel))
        return EXIT_SUCCESS;

    // 随机池（热路径外生成）：64×16B 随机 NEON 载荷。
    uint8_t pool[64 * 16];
    for (int i = 0; i < 128; ++i) {
        uint64_t x = random64();
        memcpy(pool + 8 * i, &x, 8);
    }

    uint64_t touched = 0, bad = 0;
    do {
        for (int t = 0; t < 4; ++t) {          // 四档轮换
            for (size_t i = 0; i + 16 <= st->tier[t]; i += 16) {
                uint8_t *p = st->buf + i;
                const uint8_t *src = pool + (i / 16 % 64) * 16;
                uint8_t rbuf[16];
                // 存储转发窗（asm 钉死，4 行——无 intrinsic 等价：C++ 写
                // 会被编译器消除成寄存器转发；q0/q1 写死 + GPR 传地址，
                // 仓内 fmov asm 习语；G2 objdump 门核验在位）。
                __asm__ volatile(
                    "ldr  q0, [%[src]]\n\t"
                    "str  q0, [%[ptr]]\n\t"
                    "ldr  q1, [%[ptr]]\n\t"
                    "str  q1, [%[out]]\n\t"
                    :
                    : [src] "r" (src), [ptr] "r" (p), [out] "r" (rbuf)
                    : "v0", "v1", "memory");
                if (memcmp(rbuf, src, 16) != 0) {
                    ++bad;
                    char rs[36], ws[36];
                    for (int k = 0; k < 16; ++k)
                        snprintf(rs + k * 2, 3, "%02x", rbuf[k]);
                    for (int k = 0; k < 16; ++k)
                        snprintf(ws + k * 2, 3, "%02x", src[k]);
                    report_fail_msg(
                        "l2_residency_controlled: strfwd window mismatch "
                        "(tier %d, %zu/%zu bytes, offset %zu): read=%s "
                        "wrote=%s — the store-to-load forward returned "
                        "wrong data for the random 16B payload",
                        t, st->tier[t], st->max_tier, i, rs, ws);
                    break;
                }
                ++touched;
            }
        }
    } while (test_time_condition(test));

    st->touched[self_cpu] += touched;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int l2r_finish(struct test *test)
{
    auto *st = static_cast<L2rState *>(test->data);

    uint64_t tt = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tt += st->touched[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("l2_residency_controlled: %llu bad strfwd rounds "
                        "survived to cleanup (global touched=%llu)",
                        (unsigned long long)tb,
                        (unsigned long long)tt);
        ret = EXIT_FAILURE;
    } else if (tt == 0) {
        report_fail_msg("l2_residency_controlled: nothing touched at all "
                        "(claim never won or tiers empty? global=0)");
        ret = EXIT_FAILURE;
    }

    free(st->buf);
    delete[] st->touched;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(l2_residency_controlled,
             "Controlled L2 residency gradient with a single precise-touch "
             "worker (REAL replacement for the L2_cache family's nominal "
             "residency tiers, where 192 workers x per-worker buffers made "
             "the actual per-cluster residency an uncontrolled superset): "
             "CAS-claimed sole executor touches one buffer prefix at "
             "sysfs-measured tiers {2xL1D, L2/2, 3/4xL2} plus the "
             "oversubscribed control {3/2xL2}, store-to-load forwarding "
             "window pinned by 3 lines of asm (no intrinsic equivalent — "
             "C++ would be elided to register forwarding; objdump-gated) "
             "with random 16B NEON payloads and immediate element-exact "
             "readback check (ARM64)")
    .test_init = l2r_init,
    .test_run = l2r_run,
    .test_cleanup = l2r_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
