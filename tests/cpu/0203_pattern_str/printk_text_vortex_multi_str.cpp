/* SPDX-License-Identifier: Apache-2.0 */
//
// printk_text_vortex_multi_str{5,2} — 序列③五连写公告栏判别版（0203
// 批 3 规格 3.5，本批最高优先——全覆盖盘点最大单笔欠账）。
//
// 谱系：printk_text_vortex（10-29 尸检公告栏原形：ldp x9,x10/ldp
// x11,x12/ldr x13 五寄存器抄报文 → str x9..x13 五连写掩码环 →
// **写后即读**）是全树唯一五连写真实现场形状，但写侧只有即时验
// ——无多路延迟终值判别版。批 1 只补了装侧孪生（ldp_neon_flood_
// reread），本件补写侧：与装侧 reread 构成序列③读写双侧 A/B。
//
// 形态（母体 gpr_multi_str 骨架 × 五连写现场形状）：
//   每轮 0x5A 污染 N 槽 → 五寄存器装载（ldp/ldr 房钉照抄 printk_
//   text_vortex）→ N 路 str（x9..x13 各自寄存器存各自槽——异值异址
//   =每路独立货物，N=5 直译现场；N=2 对照档）→ 间隔洪流（512KB 读
//   风暴，批 3 §3.x 硬性条款）→ 延迟终值：读回全部 N 路、对写前
//   快照（金身）逐路比对；首读影子+四归因链+seed 报文全继承
//   （multi_str_shared.h 底盘）。
//
// 判别目标：公告栏写侧（vprintk 现场）的 store 路损坏判别——
// 五连写期间单条 str 在途损坏（SINGLE-STR）/丢写（0x5A）/源装载坏
// （PRE-STORE 谱系）/检测器自咬（GHOST）。
//
// 房钉纪律：五寄存器装载+环写指针合成照抄 printk_text_vortex 原件
// asm 块（add+and 掩码环形状在位）；N 路 str 为房钉单指令形
// str x,[x]（寄存器编译器分配）。随机数据框架 RNG。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "multi_str_shared.h"

#if !defined(__aarch64__)
static int ptms_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern_str multi-str series)");
    return EXIT_SKIP;
}
DECLARE_TEST(printk_text_vortex_multi_str5, "sequence-3 five-write bulletin-board discriminator, N=5 (batch-3 item 3.5, the largest single coverage gap): the 10-29 vprintk corpse's five-register copy shape (ldp x9,x10 / ldp x11,x12 / ldr x13 over the golden text block) verbatim, its FIVE stores (x9..x13 each to its own slot — distinct values, distinct addresses, the N=5 direct translation) followed by the >=256KB interposed read flood and the DEFERRED-FINAL gate — read every path back after the storm, compare against the write-time SNAPSHOT (never the live values), first-reads shadowed, four-way attribution chain + seed in the message; the original printk_text_vortex keeps the write-and-immediately-read control arm; ldp_neon_flood_reread is the load-side twin — this pair closes sequence-3 read/write both sides")
    .test_init = ptms_skip,
    .test_run = ptms_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
DECLARE_TEST(printk_text_vortex_multi_str2, "sequence-3 five-write bulletin-board discriminator, N=2 control tier (batch-3 item 3.5): the same five-register corpse load shape with only TWO stores carrying the first two registers' values — the depth-control arm for the N=5 direct translation; >=256KB flood interpose, deferred-final gate vs the snapshot, four-way attribution + seed")
    .test_init = ptms_skip,
    .test_run = ptms_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
/* the corpse ring geometry, inherited from printk_text_vortex */
constexpr uint64_t RING_MASK = 0xffffULL;    /* 64KB ring, 8B-aligned wrap */
constexpr unsigned  NBLOCK = 5;              /* x9..x13 — five registers */
}

template <int N>
static int ptms_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent — see variants note) */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();

    /* the corpse-shaped ring buffer (write pointer + mask wrap) */
    std::vector<uint64_t> ring((RING_MASK + 1) / 8 + 8, 0);  /* +8 slack: the five-store at the wrap writes up to 32B past (inherited from the original corpse geometry) */
    uint64_t wptr = 0;
    /* golden text block — five-register corpse load source (framework RNG) */
    uint64_t golden[NBLOCK];
    for (unsigned s = 0; s < NBLOCK; ++s)
        golden[s] = msx::POISON;   /* init only; refreshed per round */

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        /* 1. fresh random text block — the corpse's five-register cargo */
        for (unsigned s = 0; s < NBLOCK; ++s)
            golden[s] = random64();
        uint64_t golden_snap[NBLOCK];
        memcpy(golden_snap, golden, sizeof(golden));   /* write-time SNAPSHOT */

        /* 2. poison the N target slots — a lost write reads 0x5A */
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * N;
        for (int k = 0; k < N; ++k)
            z[base + k] = msx::POISON;

        /* 3. the corpse five-register load + ring-pointer compose (asm
         *    verbatim from printk_text_vortex: ldp/ldp/ldr + add) */
        uint64_t r0, r1, r2, r3, r4;
        uint64_t w = (wptr + 8) & RING_MASK;
        w &= ~7ULL;
        const uint64_t *g = golden;
        uint64_t *rp = ring.data();
        asm volatile(
            "ldp x9,  x10, [%[g], #0]\n\t"
            "ldp x11, x12, [%[g], #16]\n\t"
            "ldr  x13,      [%[g], #32]\n\t"
            "add  x20, %[rp], %[w]\n\t"
            /* the corpse's own write face, verbatim: the five registers
             * stored into the masked ring (kept so the ring write path
             * stays live exactly as it was for its victims) */
            "str  x9,  [x20]\n\t"
            "str  x10, [x20, #8]\n\t"
            "str  x11, [x20, #16]\n\t"
            "str  x12, [x20, #24]\n\t"
            "str  x13, [x20, #32]\n\t"
            /* capture the five register values out to C++ (mov, not a
             * second store — the values feed the N-path zone stores) */
            "mov  %[r0], x9\n\t"
            "mov  %[r1], x10\n\t"
            "mov  %[r2], x11\n\t"
            "mov  %[r3], x12\n\t"
            "mov  %[r4], x13\n\t"
            : [r0] "=r"(r0), [r1] "=r"(r1), [r2] "=r"(r2), [r3] "=r"(r3), [r4] "=r"(r4)
            : [g] "r"(g), [rp] "r"(rp), [w] "r"(w)
            : "x9", "x10", "x11", "x12", "x13", "x20", "memory");
        wptr = w;
        /* the register values we store onward to the multi-str zone:
         * take them from the ring read-back (keeps the corpse shape AND
         * gives us the five values in C++ registers) */
        const uint64_t regs[NBLOCK] = { r0, r1, r2, r3, r4 };

        /* 4. N-path multi-str: register k to slot k (distinct values,
         *    distinct addresses — the bulletin-board write face) */
        for (int k = 0; k < N; ++k)
            z[base + k] = regs[k];

        /* 5. the >=256KB interposed read flood (batch-3 §3.x clause) */
        msx::read_flood(d->flood);

        /* 6. deferred-final gate: read every path back AFTER the storm,
         *    first-reads shadowed, compare against the SNAPSHOT */
        uint64_t shadow[N];
        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        uint64_t want[N];
        for (int k = 0; k < N; ++k)
            want[k] = golden_snap[k];
        bool bad = false;
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want[k]);
        if (bad) {
            msx::report_four(test, round, self, z, base, N, want, shadow,
                             "(five-write bulletin board)");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int ptms_init5(struct test *test) { return msx::init(test, 1024, 5); }
static int ptms_init2(struct test *test) { return msx::init(test, 1024, 2); }
static int ptms_run5(struct test *t, int c) { return ptms_run<5>(t, c); }
static int ptms_run2(struct test *t, int c) { return ptms_run<2>(t, c); }

DECLARE_TEST(printk_text_vortex_multi_str5, "sequence-3 five-write bulletin-board discriminator, N=5 (batch-3 item 3.5, the largest single coverage gap): the 10-29 vprintk corpse's five-register copy shape (ldp x9,x10 / ldp x11,x12 / ldr x13 over the golden text block) verbatim, its FIVE stores (x9..x13 each to its own slot — distinct values, distinct addresses, the N=5 direct translation) followed by the >=256KB interposed read flood and the DEFERRED-FINAL gate — read every path back after the storm, compare against the write-time SNAPSHOT (never the live values), first-reads shadowed, four-way attribution chain + seed in the message; the original printk_text_vortex keeps the write-and-immediately-read control arm; ldp_neon_flood_reread is the load-side twin — this pair closes sequence-3 read/write both sides")
    .test_init = ptms_init5,
    .test_run = ptms_run5,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(printk_text_vortex_multi_str2, "sequence-3 five-write bulletin-board discriminator, N=2 control tier (batch-3 item 3.5): the same five-register corpse load shape with only TWO stores carrying the first two registers' values — the depth-control arm for the N=5 direct translation; >=256KB flood interpose, deferred-final gate vs the snapshot, four-way attribution + seed")
    .test_init = ptms_init2,
    .test_run = ptms_run2,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
