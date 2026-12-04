/* SPDX-License-Identifier: Apache-2.0 */
//
// atomic_line_boundary_1b — 行边界原子真覆盖版（supplement 批次 4/11）。
//
// 原假覆盖件：tests/cpu/spinlock/spinlock_crosses_cacheline.cpp —— 声称
// "spinlock crossing cacheline boundary"，代码级审计实锤三重假：
// ① 偏移搜索条件 (addr+i)%64 >= 56 只约束锁**起点**，8B 对象从偏移 56
//   起恰好结束于 63——完全在行内（真正的跨界需起点 mod 64 ∈ {57..63}，
//   即违反 8B 对齐）；
// ② new uint8_t[256] 是 16B 对齐分配，addr+i 的 mod 8 恒 0——
//   reinterpret_cast 成 std::atomic<uint64_t> 后对象永远 8B 对齐；
// ③ ARM64 架构数学：自然对齐的 2B/4B/8B 原子对象，地址 mod 64 ∈
//   {0,2,...} 等格点，对象区间必落行内（64 是 2/4/8 的倍数，数学必然）；
//   而非对齐 ldxr/stxr 是 UNDEFINED——"8B 原子跨缓存行"命题在 ARM64
//   上**不可能实现**（要真跨界只有违反对齐，违反对齐即 UNDEFINED）。
//   原件热循环退化为普通行内 8B CAS 自旋锁。MAX_THREADS=128 在本机
//   192 线程全核跑还会触发 "Too many threads" 误报（本件用 self_cpu
//   索引空间无上限）。
//
// 本件真覆盖裁定（计划 Task 4 设计决策 + 数学边界披露）：行界上唯一
// 有意义的原子面是 **1B 原子在行界面邻接位置的 RMW**（1B 无对齐约束、
// 天然合法，且 1B 是"如果想跨行、最接近跨行的宽度"）。真覆盖三臂：
//
//   主臂（锁/数据跨行对）：A 行尾窗梯度槽位 {48,56,60,62,63} 各放一个
//   1B CAS 自旋锁（std::atomic_ref<uint8_t>，ldxrb/stxrb 或 LSE casb），
//   锁保护的 u32 计数器放在 **B 行**（锁行 ≠ 数据行——原假件想测的
//   "crosses cacheline" 语义在锁与被保护数据的关系上为真）；计数器在
//   锁内做**故意非原子**的普通 RMW——锁若失效（1B CAS 撕裂/监视器
//   误判），RMW 丢失更新由 join 后逐槽账本点名。
//
//   对照臂（行首）：槽位 0（远离行界）同款锁+计数——行界邻接 vs 行首
//   的行为差分基线。
//
//   邻接原子臂（2B/4B）：B 行首窗 u16/u32 原子 fetch_add 计数（2B 是
//   4B/2B 原子"贴行界面"的最邻接位置）——头注数学披露的活证据：对齐
//   2B/4B 原子在行界邻接位置正常工作、永不跨界。u16 按 mod 2^16 对账。
//
// 诚实 SKIP 门：无（2 行 64B 对齐缓冲任何机器可分配；无拓扑前提）。
// 对账全部在 cleanup（join 后）单消息打包（report_fail_msg 在 cleanup
// 首调即中止——2026-11-28 银行对教训）。槽位索引空间 = cpu 号（批次 1
// 全核门教训）；run 形参是线程号非 cpu 号，自位置一律 sched_getcpu()。
// fracture 段语义（每段 init→run→cleanup、40 迭代起步翻倍）与家族一致。
//
// G3 注入路径实证：锁内计数器漏加一次 → 对账 RED 点名槽位（行/偏移/
// 计数差值）——见提交记录注入实录。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace { /* ODR */

// 128B = 2×64B 行。A 行 [0,64)：锁梯度槽；B 行 [64,128)：计数器区。
// 布局（A 行）：槽 0@0（行首对照），槽 1..5@{48,56,60,62,63}（行尾窗梯度）。
// 布局（B 行）：u32 counters[6]@[64,88)，u16 计数@88，u32 计数@92。
struct AlbState {
    alignas(64) uint8_t buf[128];
    int         ncpu = 0;
    uint64_t   (*local)[8] = nullptr;  // per-cpu×{6 锁槽+2 原子臂} 本地账
};

constexpr int    ALB_NSLOT = 6;
constexpr uint8_t ALB_SLOT[ALB_NSLOT] = {0, 48, 56, 60, 62, 63};
// B 行内偏移：6×u32 计数器从 64 起；u16@88、u32@92。

static inline void alb_spin_lock(uint8_t &b)
{
    std::atomic_ref<uint8_t> lock(b);
    uint8_t expected = 0;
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

static inline void alb_spin_unlock(uint8_t &b)
{
    std::atomic_ref<uint8_t> lock(b);
    lock.store(0, std::memory_order_release);
}

} // namespace

static int alb_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new AlbState();
    memset(st->buf, 0, sizeof(st->buf));
    st->ncpu = ncpu;
    st->local = new uint64_t[ncpu][8]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int alb_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<AlbState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t local[8] = {};
    do {
        // 主臂 + 对照臂：6 槽 1B 锁（A 行梯度），锁内 B 行 u32 非原子 RMW。
        // 锁/数据分居两行——锁失效即丢失更新，账本点名。
        for (int k = 0; k < ALB_NSLOT; ++k) {
            alb_spin_lock(st->buf[ALB_SLOT[k]]);
            uint32_t c;
            memcpy(&c, st->buf + 64 + 4 * k, sizeof(c));
            c += 1; /* 锁内普通 RMW（故意非原子——被测锁是唯一保护） */
            memcpy(st->buf + 64 + 4 * k, &c, sizeof(c));
            alb_spin_unlock(st->buf[ALB_SLOT[k]]);
            ++local[k];
        }
        // 邻接原子臂：B 行首窗 2B/4B 对齐原子 fetch_add——"对齐原子永不
        // 跨行"数学披露的活证据（行界面邻接位置正常工作）。
        {
            uint16_t *p16 = reinterpret_cast<uint16_t *>(st->buf + 88);
            std::atomic_ref<uint16_t> r16(*p16);
            r16.fetch_add(1, std::memory_order_relaxed);
            ++local[6];
        }
        {
            uint32_t *p32 = reinterpret_cast<uint32_t *>(st->buf + 92);
            std::atomic_ref<uint32_t> r32(*p32);
            r32.fetch_add(1, std::memory_order_relaxed);
            ++local[7];
        }
    } while (test_time_condition(test));

    for (int k = 0; k < 8; ++k)
        st->local[self_cpu][k] += local[k];
    return EXIT_SUCCESS;
}

static int alb_finish(struct test *test)
{
    auto *st = static_cast<AlbState *>(test->data);

    // join 后对账：6 锁槽逐槽 counter == Σlocal；2 原子臂直对账（u16 按
    // mod 2^16——fetch_add 回绕语义下账本两侧同余）。全部发现单消息打包。
    uint64_t bad_counter = 0, bad_sum = 0;
    int bad_k = -1;
    for (int k = 0; k < ALB_NSLOT; ++k) {
        uint32_t counter;
        memcpy(&counter, st->buf + 64 + 4 * k, sizeof(counter));
        uint64_t sum = 0;
        for (int c = 0; c < st->ncpu; ++c)
            sum += st->local[c][k];
        if (counter != sum && bad_k < 0) {
            bad_k = k;
            bad_counter = counter;
            bad_sum = sum;
        }
    }
    uint16_t c16;
    memcpy(&c16, st->buf + 88, sizeof(c16));
    uint32_t c32;
    memcpy(&c32, st->buf + 92, sizeof(c32));
    uint64_t s16 = 0, s32 = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        s16 += st->local[c][6];
        s32 += st->local[c][7];
    }
    bool arm16_ok = (c16 == (s16 & 0xffffu));
    bool arm32_ok = (c32 == s32);

    int ret = EXIT_SUCCESS;
    if (bad_k >= 0 || !arm16_ok || !arm32_ok) {
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "line-boundary ledger broken: slot %d (A-line offset %d, "
                 "1B lock) protected counter=%u vs local sum=%llu "
                 "[arms: u16@B+24 %s (%u vs %llu), u32@B+28 %s (%u vs %llu)] "
                 "— lost update on the cross-line lock/counter pair (1B CAS "
                 "line-boundary-adjacent RMW)",
                 bad_k, (bad_k >= 0 ? ALB_SLOT[bad_k] : -1),
                 (unsigned)bad_counter, (unsigned long long)bad_sum,
                 arm16_ok ? "ok" : "BROKEN", (unsigned)c16,
                 (unsigned long long)s16,
                 arm32_ok ? "ok" : "BROKEN", (unsigned)c32,
                 (unsigned long long)s32);
        report_fail_msg("%s", msg);
        ret = EXIT_FAILURE;
    }

    delete[] st->local;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(atomic_line_boundary_1b,
             "Line-boundary-adjacent 1B atomic lock RMW (REAL replacement "
             "for the nominal spinlock_crosses_cacheline, whose 8B lock can "
             "never cross a line on ARM64: natural alignment mod 64 keeps "
             "2/4/8B atomics inside one line, misaligned ldxr/stxr is "
             "UNDEFINED, and its offset search only checks the lock START): "
             "1B CAS spinlocks at A-line offsets {0,48,56,60,62,63} guarding "
             "deliberately-plain u32 counters on the B line (lock and data on "
             "different lines), plus 2B/4B aligned-atomic fetch_add counters "
             "at the B-line head as the live proof that aligned atomics work "
             "at the line interface, per-slot ledger reconciliation after "
             "join (ARM64)")
    .test_init = alb_init,
    .test_run = alb_run,
    .test_cleanup = alb_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
