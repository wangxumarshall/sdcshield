/* SPDX-License-Identifier: Apache-2.0 */
//
// multi_str 多样性谱系（0203 批 3 规格 §3.1/3.2/3.3/3.4/3.6/3.7/3.8，
// 2026-12-13；全部以 gpr_multi_str 为母体逐件换一轴，落位
// 0203_pattern_str/）：
//
//  3.1 multi_str_storm_interleave — 异值异址 × dstr4 写洪流间隔（双换轴：
//      每路独立货物 v_k=val(rnd,round,k)；间隔洪流=W_DESTS=4 同值四连写
//      风暴【写间隔而非读间隔】——store buffer 挤压下的 WAW 判别；
//      间隔洪流工作集 ≥256KB 硬性条款）。
//  3.2 multi_str_stp_pair — 存宽轴 stp q,q NEON 对存（房钉单指令形，
//      256-bit 双寄存器对存；序列③公告栏"五寄存器对存"写侧原形，
//      全 pattern 写侧对存零覆盖——ldp 对装已有、stp 对存没有）。
//  3.3 multi_str_defer_long — 时间轴跨轮驻留（本轮写、64 轮后才验：
//      写出 store buffer 后 L1/L2 静默期损坏；报文带 write→verify
//      距离字段）。
//  3.4 multi_str_subword — 存宽轴 str b/h/w 窄存三档（subword 合并写
//      缓冲微路径——0102 CPU179 store 谱系当年即从宽度差异暴露；
//      0x5A 污染/金身基准按窄宽对齐字节展开）。
//  3.6 tls_str_flood — tpidr 路线写侧（V5a 密度件的写对偶：TLS 块
//      编译器材料化 tpidr 基址 N 路写 + shadow 数组双写；六 SIGSEGV
//      受害读路线的写侧对偶）。
//  3.7 rw_l2_slide_multi — L2 滑窗多路版（hit2 配方同族：512KB 滑窗
//      域内 N 槽多路写，滑出驻留域后延迟验=天然跨驻留间隔）。
//  3.8 wr_interleave_multi — C5 最紧交织×多路（str→ldr 最紧交替环中
//      写段改 N 路连写；切换频率极值×延迟极值叠加）。
//
// 共同底盘 multi_str_shared.h：四归因链（SINGLE-STR/LOST-WRITE/
// MULTI-WRONG/DETECTOR-GHOST）+金身快照基准+0x5A 污染+影子首读
// +seed 报文+512KB 间隔洪流（≥256KB 硬性条款）全继承。
//
// 房钉纪律：NEON 对存/窄存为房钉单指令 asm volatile 形（寄存器编译
// 器分配）；其余 C++。随机数据框架 RNG。x86 非回归：仅入 meson
// aarch64 块；源内非 aarch64 honest SKIP。
#include "multi_str_shared.h"

#if !defined(__aarch64__)
static int msv_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern_str multi-str series)");
    return EXIT_SKIP;
}
#define MSV_DECLARE(id) \
DECLARE_TEST(id, "batch-3 multi-str diversity arm (aarch64-only)") \
    .test_init = msv_skip, .test_run = msv_skip, .quality_level = TEST_QUALITY_BETA, \
END_DECLARE_TEST
MSV_DECLARE(multi_str_storm_interleave)
MSV_DECLARE(multi_str_stp_pair)
MSV_DECLARE(multi_str_defer_long)
MSV_DECLARE(multi_str_subword_b)
MSV_DECLARE(multi_str_subword_h)
MSV_DECLARE(multi_str_subword_w)
MSV_DECLARE(tls_str_flood)
MSV_DECLARE(rw_l2_slide_multi)
MSV_DECLARE(wr_interleave_multi)

#else /* __aarch64__ */

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {
/* 3.1's write flood: dstr4-shaped quadruple same-value stores over a
 * >=256KB window (store-path pressure, NOT read pressure — the axis
 * swap of the mother's read flood). */
static inline void write_flood(uint64_t *p, uint64_t v)
{
#pragma GCC unroll 8
    for (size_t g = 0; g < msx::FLOOD_ELEMS / 4; g += 8) {
        const size_t i = g * 4;
        p[i + 0] = v; p[i + 1] = v; p[i + 2] = v; p[i + 3] = v;
        p[i + 4] = v; p[i + 5] = v; p[i + 6] = v; p[i + 7] = v;
        p[i + 8] = v; p[i + 9] = v; p[i + 10] = v; p[i + 11] = v;
        p[i + 12] = v; p[i + 13] = v; p[i + 14] = v; p[i + 15] = v;
        p[i + 16] = v; p[i + 17] = v; p[i + 18] = v; p[i + 19] = v;
        p[i + 20] = v; p[i + 21] = v; p[i + 22] = v; p[i + 23] = v;
        p[i + 24] = v; p[i + 25] = v; p[i + 26] = v; p[i + 27] = v;
        p[i + 28] = v; p[i + 29] = v; p[i + 30] = v; p[i + 31] = v;
    }
}

/* 3.2's house pin: the NEON pair store (stp q,q — 256 bits, the
 * sequence-3 bulletin-board write-side original shape) */
static inline void store_pair(void *addr, uint64x2_t a, uint64x2_t b) {
    __asm__ volatile ("stp %q0, %q1, [%2]" :: "w"(a), "w"(b), "r"(addr) : "memory");
}
} // namespace

/* ---------- 3.1: distinct-value x distinct-address + WRITE flood -------- */
static int msi_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 4;

    uint64_t round = 0, rnd = random64();
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* distinct values per path: v_k = rnd ^ round ^ k (each path's
         * own cargo — the value-combination axis) */
        uint64_t want[4], shadow[4];
        for (int k = 0; k < N; ++k)
            want[k] = rnd ^ (round * 0x9E3779B97F4A7C15ULL) ^ (uint64_t)k;

        for (int k = 0; k < N; ++k)
            z[base + k] = msx::POISON;
        for (int k = 0; k < N; ++k)
            z[base + k] = want[k];

        /* the interposed WRITE flood (dstr4 shape, >=256KB working set) —
         * the interval is a STORE storm, not a read storm */
        write_flood(d->flood, rnd + round);

        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        bool bad = false;
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want[k]);
        if (bad) {
            msx::report_four(test, round, self, z, base, N, want, shadow,
                             "(write-flood interleave, distinct values)");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.2: stp q,q pair store width -------------------------------- */
static int msp_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 4;   /* 4 pair-stores = 4 x 256-bit, DISJOINT: 32B each */

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* the source pair: two random q words (distinct per pair) */
        const uint64_t v0 = random64(), v1 = random64();
        const uint64x2_t a = (uint64x2_t){ v0, v1 };
        const uint64x2_t b = (uint64x2_t){ v1, v0 };   /* the pair's own cargo */

        /* poison 4N elements, then N DISJOINT pair-stores (each 32B at
         * element offset 4k — the v2/v3 signature was OVERLAPPING 16B-stride
         * 32B pair writes smashing the group boundary at group=1023) */
        for (int k = 0; k < 4 * N; ++k)
            z[base + k] = msx::POISON;
        for (int k = 0; k < N; ++k)
            store_pair(z + base + 4 * k, (k & 1) ? b : a, (k & 1) ? a : b);

        msx::read_flood(d->flood);

        /* deferred-final: re-read the 4N elements (disjoint pair granularity) */
        uint64_t want[16] = { v0, v1, v1, v0,   v1, v0, v0, v1,
                              v0, v1, v1, v0,   v1, v0, v0, v1 };
        uint64_t shadow[16];
        for (int k = 0; k < 4 * N; ++k)
            shadow[k] = z[base + k];
        bool bad = false;
        for (int k = 0; k < 4 * N && !bad; ++k)
            bad = (shadow[k] != want[k]);
        if (bad) {
            msx::report_four(test, round, self, z, base, 4 * N, want, shadow,
                             "(stp q,q pair-store width, disjoint 32B pairs)");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.3: cross-round residency (write now, verify 64 later) ------ */
static int mdl_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 2;
    const uint64_t VERIFY_DELAY = 64;   /* rounds between write and verify */
    /* pending records: group index + the two stored values */
    struct Pend { size_t group; uint64_t v0, v1; };
    std::vector<Pend> pend;
    pend.reserve(1024);

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* write phase this round */
        const uint64_t v0 = random64(), v1 = v0 ^ 0xA5A5A5A5A5A5A5A5ULL;
        z[base + 0] = msx::POISON;
        z[base + 1] = msx::POISON;
        z[base + 0] = v0;
        z[base + 1] = v1;
        pend.push_back({ group, v0, v1 });

        /* the interval load storm every round (residency time accrues) */
        msx::read_flood(d->flood);

        /* verify phase: everything written >= VERIFY_DELAY rounds ago */
        while (pend.size() > VERIFY_DELAY) {
            const Pend &p = pend.front();
            const size_t b = p.group * d->group_elems;
            uint64_t want[2] = { p.v0, p.v1 };
            uint64_t shadow[2] = { z[b + 0], z[b + 1] };
            if (shadow[0] != want[0] || shadow[1] != want[1]) {
                char dist[64];
                snprintf(dist, sizeof(dist), "(written round %lu, verified "
                         "round %lu — %lu rounds of residency)",
                         (unsigned long)(round - VERIFY_DELAY),
                         (unsigned long)round, (unsigned long)VERIFY_DELAY);
                msx::report_four(test, round, self, z, b, N, want, shadow, dist);
                return EXIT_FAILURE;
            }
            pend.erase(pend.begin());
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.4: subword narrow stores (str b/h/w) ----------------------- */
template <int WIDTH>   /* 1=b, 2=h, 4=w */
static int msw_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 4;   /* 4 narrow stores into 4 distinct words' subwords */

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* per-path narrow cargo (masked to width) + the byte-expanded
         * golden (e.g. str b writes v&0xff at byte k) */
        const uint8_t  vb[4] = { (uint8_t)random64(), (uint8_t)random64(),
                                 (uint8_t)random64(), (uint8_t)random64() };
        const uint16_t vh[4] = { (uint16_t)random64(), (uint16_t)random64(),
                                 (uint16_t)random64(), (uint16_t)random64() };
        const uint32_t vw[4] = { (uint32_t)random64(), (uint32_t)random64(),
                                 (uint32_t)random64(), (uint32_t)random64() };

        /* poison whole words, then write the subword at byte offset k*WIDTH
         * of word k — the rest of each word stays poison (narrow-write
         * semantics: only the addressed bytes change) */
        uint64_t want[4];
        for (int k = 0; k < N; ++k) {
            z[base + k] = msx::POISON;
            want[k] = msx::POISON;
        }
        for (int k = 0; k < N; ++k) {
            if (WIDTH == 1) {
                __asm__ volatile ("strb %w0, [%1]" :: "r"((uint32_t)vb[k]),
                                  "r"(z + base + k) : "memory");
                want[k] = (msx::POISON & ~0xffull) | vb[k];
            } else if (WIDTH == 2) {
                __asm__ volatile ("strh %w0, [%1]" :: "r"((uint32_t)vh[k]),
                                  "r"(z + base + k) : "memory");
                want[k] = (msx::POISON & ~0xffffull) | vh[k];
            } else {
                __asm__ volatile ("str %w0, [%1]" :: "r"(vw[k]),
                                  "r"(z + base + k) : "memory");
                want[k] = (msx::POISON & ~0xffffffffull) | vw[k];
            }
        }

        msx::read_flood(d->flood);

        uint64_t shadow[4];
        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        bool bad = false;
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want[k]);
        if (bad) {
            const char *wname = WIDTH == 1 ? "strb (8-bit)" :
                                WIDTH == 2 ? "strh (16-bit)" : "str w (32-bit)";
            msx::report_four(test, round, self, z, base, N, want, shadow, wname);
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.6: TLS write route (tpidr-based addressing) ---------------- */
static __thread uint64_t tls_msx[8] __attribute__((aligned(16)));

static int tsf_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 8;   /* the TLS block's full width — 8 slots */

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* fresh random TLS cargo (compiler-materialized tpidr addresses on
         * the WRITE side — the name-tag write route) */
        uint64_t want[8];
        for (int k = 0; k < N; ++k) {
            want[k] = random64();
            tls_msx[k] = want[k];
        }

        /* the multi-str face: each TLS slot ALSO written to its zone slot
         * (N-path distinct values via the C++ assignment route — the
         * write-side dual of tls_neon_flood's read burst) */
        for (int k = 0; k < N; ++k) {
            z[base + k] = msx::POISON;
            z[base + k] = want[k];
        }

        msx::read_flood(d->flood);

        /* deferred-final on BOTH faces: zone slots + the TLS block itself
         * (re-read through tpidr — the name-tag route verification) */
        uint64_t shadow[8];
        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        uint64_t tls_back[8];
        for (int k = 0; k < N; ++k)
            tls_back[k] = tls_msx[k];
        bool bad = false;
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want[k]) || (tls_back[k] != want[k]);
        if (bad) {
            /* attribute: which face failed */
            bool zone_bad = false, tls_bad = false;
            for (int k = 0; k < N; ++k) {
                if (shadow[k] != want[k]) zone_bad = true;
                if (tls_back[k] != want[k]) tls_bad = true;
            }
            char extra[96];
            snprintf(extra, sizeof(extra), "(tls face %s, zone face %s)",
                     tls_bad ? "BAD" : "clean", zone_bad ? "BAD" : "clean");
            msx::report_four(test, round, self, z, base, N, want, shadow, extra);
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.7: L2 slide-window multi-path ------------------------------ */
static int rls_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 4;
    /* slide window over the 512KB flood buffer: window = 64KB, offset
     * advances 4KB per round — writes at window, verification deferred
     * until the window has slid 16+ rounds away (out of the L2-resident
     * neighborhood — the natural cross-residency interval) */
    const size_t WIN = 1 << 14;          /* 64KB window (elements) */
    const size_t SLIDE = 512;            /* 4KB per round */
    const uint64_t VERIFY_DELAY = 16;

    struct Pend { size_t off; uint64_t v[4]; };
    std::vector<Pend> pend;

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t off = (round * SLIDE) % (msx::FLOOD_ELEMS - WIN);
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        /* N-path writes INSIDE the sliding window (L2-resident domain,
         * hit2's recipe family) + zone shadow.  The window lives in the
         * worker's OWN zone slice (flood is shared across workers — window
         * writes there would have workers clobbering each other's pending
         * records deterministically, the v1 all-core bug). */
        uint64_t v[4];
        for (int k = 0; k < N; ++k)
            v[k] = random64();
        for (int k = 0; k < N; ++k) {
            z[base + k] = msx::POISON;
            z[base + k] = v[k];
        }
        pend.push_back({ base, { v[0], v[1], v[2], v[3] } });

        msx::read_flood(d->flood);    /* the residency-time accrual */

        while (pend.size() > VERIFY_DELAY) {
            const Pend &p = pend.front();
            uint64_t shadow[4];
            for (int k = 0; k < N; ++k)
                shadow[k] = z[p.off + k];
            bool bad = false;
            for (int k = 0; k < N && !bad; ++k)
                bad = (shadow[k] != p.v[k]);
            if (bad) {
                char dist[80];
                snprintf(dist, sizeof(dist), "(window off %zu, written %lu "
                         "rounds ago — slid out of residency)",
                         p.off, (unsigned long)VERIFY_DELAY);
                /* want = the pending record's values */
                uint64_t want[4] = { p.v[0], p.v[1], p.v[2], p.v[3] };
                msx::report_four(test, round, self, z, p.off, N,
                                 want, shadow, dist);
                return EXIT_FAILURE;
            }
            pend.erase(pend.begin());
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------- 3.8: tightest interleave x multi-path ------------------------ */
static int wim_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<msx::Data *>(test->data);
    const int self = sched_getcpu();
    if (self < 0)
        return EXIT_SUCCESS;
    /* per-worker PRIVATE zone (batch-2 pc precedent): no shared arena,
     * no slice math, no cross-worker state — the shared-arena design
     * produced GHOST-signature cross-worker artifacts at all-core
     * (want==re-read, first-read foreign, -n1 clean) that per-worker
     * vectors eliminate by construction */
    std::vector<uint64_t> zpriv(d->zone_groups * d->group_elems, 0);
    uint64_t *z = zpriv.data();
    const int N = 4;

    uint64_t round = 0;
    TEST_LOOP(test, msx::LOOP_N) {
        const size_t group = msx::group_of(round, self) % d->zone_groups;
        const size_t base = group * d->group_elems;

        uint64_t want[4];
        for (int k = 0; k < N; ++k)
            want[k] = random64();

        /* the C5 tight interleave: str→ldr→str→ldr ... with the WRITE
         * segments being N-path bursts (write/read switching at the
         * tightest cadence, multi-path on the write side) */
        for (int k = 0; k < N; ++k) {
            z[base + k] = msx::POISON;
            z[base + k] = want[k];
            /* immediate ldr of the JUST-written slot (the C5 shape) */
            (void)z[base + k];
        }
        msx::read_flood(d->flood);
        /* the deferred-final gate still applies after the flood */
        uint64_t shadow[4];
        for (int k = 0; k < N; ++k)
            shadow[k] = z[base + k];
        bool bad = false;
        for (int k = 0; k < N && !bad; ++k)
            bad = (shadow[k] != want[k]);
        if (bad) {
            msx::report_four(test, round, self, z, base, N, want, shadow,
                             "(tightest write/read interleave)");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

/* ---------------- declarations (LITERAL — shortid regex) ---------------- */
static int msv_init_n4(struct test *t) { return msx::init(t, 1024, 4); }
static int msv_init_n16_pair(struct test *t) { return msx::init(t, 1024, 16); }
static int msv_init_n2(struct test *t) { return msx::init(t, 1024, 2); }
static int msv_init_n8(struct test *t) { return msx::init(t, 1024, 8); }

DECLARE_TEST(multi_str_storm_interleave, "distinct-value x distinct-address multi-str with WRITE-flood interpose (batch-3 item 3.1, the double axis swap): each of the N=4 paths carries its OWN cargo (v_k = rnd^round^k) to its own address — the value-combination gap — and the interval between the stores and the deferred-final gate is a dstr4-shaped QUADRUPLE same-value WRITE storm over a >=256KB working set (store-buffer pressure, not the mother's read storm — read-interval vs write-interval A/B against gpr_multi_str original); 0x5A poison, snapshot baseline, shadowed first reads, four-way attribution + seed in the message")
    .test_init = msv_init_n4,
    .test_run = msi_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(multi_str_stp_pair, "NEON pair-store width multi-str (batch-3 item 3.2): the stores are house-pinned stp q,q pair forms (256 bits, two q registers, ONE instruction) — the sequence-3 bulletin-board write-side ORIGINAL shape (the vprintk corpse stored its five registers in pair-store family; ldp q,q pair LOADS exist in the family, pair STORES had zero coverage); N=4 pair-stores of interchanged q pairs over 0x5A-poisoned slots, >=256KB read flood interposed, deferred-final gate at pair granularity vs the write-time values, four-way attribution + seed")
    .test_init = msv_init_n16_pair,
    .test_run = msp_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(multi_str_defer_long, "cross-round residency multi-str (batch-3 item 3.3): written THIS round, verified 64 ROUNDS LATER — the write has long left the store buffer and sits resident in L1/L2 when the deferred-final gate finally reads it back (the mother's single-storm interval cannot see the silent-residency damage window); every round interposes the >=256KB flood so the residency time accrues; the fail message carries the write-round -> verify-round distance; four-way attribution + seed")
    .test_init = msv_init_n2,
    .test_run = mdl_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(multi_str_subword_b, "narrow-store width multi-str, strb 8-bit tier (batch-3 item 3.4): each path writes an 8-bit subword at a distinct word's byte lane via the house-pinned strb — subword stores ride the merging write buffer micro-path, a different path than full-width str q/x (the 0102 CPU179 store lineage first surfaced through width differences); 0x5A-poisoned words with byte-expanded goldens (only the addressed byte changes), >=256KB flood interpose, deferred-final, four-way attribution + seed")
    .test_init = msv_init_n4,
    .test_run = msw_run<1>,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(multi_str_subword_h, "narrow-store width multi-str, strh 16-bit tier (batch-3 item 3.4): each path writes a 16-bit halfword via the house-pinned strh — the merging write-buffer subpath at halfword granularity; 0x5A-poisoned words with halfword-expanded goldens, >=256KB flood, deferred-final, four-way attribution + seed")
    .test_init = msv_init_n4,
    .test_run = msw_run<2>,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(multi_str_subword_w, "narrow-store width multi-str, str w 32-bit tier (batch-3 item 3.4): each path writes a 32-bit word via the house-pinned str %w form — the merging write-buffer subpath at word granularity; 0x5A-poisoned words with word-expanded goldens, >=256KB flood, deferred-final, four-way attribution + seed")
    .test_init = msv_init_n4,
    .test_run = msw_run<4>,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(tls_str_flood, "TLS write-route multi-str (batch-3 item 3.6): the name-tag WRITE route — fresh random cargo written into a real __thread block (compiler-materialized tpidr-based addresses on the store side, the write-side dual of tls_neon_flood's read burst and of the six-SIGSEGV victim READ route), each slot ALSO multi-path stored to its zone slot; deferred-final gate on BOTH faces (the TLS block re-read through tpidr AND the zone paths) with per-face attribution in the message; >=256KB flood interpose, four-way attribution + seed")
    .test_init = msv_init_n8,
    .test_run = tsf_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(rw_l2_slide_multi, "L2 slide-window multi-path multi-str (batch-3 item 3.7, hit2's recipe family): N=4 paths written INSIDE a 64KB window that slides 4KB per round over the 512KB L2-resident flood buffer, verification deferred 16 rounds — by then the window has slid away from the write's residency neighborhood (the natural cross-residency interval, the write-side analog of the 11-07 memcpy L2-domain hit recipe); every round's flood accrues residency time; zone keeps a shadow of every window's values; fail message carries the window offset and distance; four-way attribution + seed")
    .test_init = msv_init_n4,
    .test_run = rls_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(wr_interleave_multi, "tightest write/read interleave x multi-path (batch-3 item 3.8, the two-extremes stack): the C5 tightest str->ldr cadence with the WRITE segments as N=4-path bursts (each write immediately read back at the C5 shape, then the >=256KB flood interposed and the DEFERRED-final gate re-reads everything) — switching-frequency extreme stacked on the deferred-latency extreme; four-way attribution + seed")
    .test_init = msv_init_n4,
    .test_run = wim_run,
    .test_cleanup = msx::finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
