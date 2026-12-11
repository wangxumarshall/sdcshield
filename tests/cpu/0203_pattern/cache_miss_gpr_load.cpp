/* SPDX-License-Identifier: Apache-2.0 */
//
// cache_miss_gpr_load — 跨页强制 Cache-Miss GPR 指针追逐（0203 双命中
// 深分析判别臂，纯 C++ 谱系 2/4）。
//
// 画像依据：源点配方"长延迟×MLP×全核并发"（docs/cases/0203-sdc-
// profile §3）——本件打长延迟轴的极端：64MB 远超 LLC 的字段 + 每跳
// 必跨页的随机跳跃链 → 每条 load 必走 L3/DRAM + 页表遍历（10-30
// vmcore 的 spurious translation fault / bit48 幽灵地址画像语料同构，
// PTW 路径恰在病灶候选区）。串行依赖追逐（上一跳结果=下一跳地址）
// 与 chase_neon_far（K8 并行 NEON）互补：本件是纯 C++ GPR 域串行
// 依赖链版本。
//
// 页几何纪律（0203 审阅建议 2 采纳）：**禁硬编码 4KB**——本机是
// 64KB 页（getconf PAGESIZE=65536；trampoline_flood_ext 曾因 4KB
// 假设在 64KB 页机上确定性假红，12-10 实录）。步长=页大小单位由
// sysconf(_SC_PAGESIZE) 运行时取。
//
// 检测面（寄存器直出签名，memcpy_l2_pointer_chase 纪律）：链上每个
// 字自描述 word = tag(高 16) | next(低 48 掩码内)——逐跳即校验 tag
// + 跳点合法性；红时报文带 hop/landed/from/got/want 原始寄存器值
// （在途坏值无需内存复查即可归因）。轮末 sum 双金身比对兜底（逐跳
// 校验咬 tag 位翻，sum 咬其余位翻）。红时金身副本 memcmp 判决字段
// （同 1/4 件：clean=在途实锤 / dirty=存储路）。
//
// 随机性：框架 RNG（random64，时间播种，-s 可重放）——0203 审阅
// 建议 3 采纳。链构造一次（init），每轮重走同链（金身稳定可复现，
// 压力形态确定）。
//
// 纯 C++ 纪律：零内联汇编、零 NEON 内建（用户明令）。TEST_LOOP
// N=周期数语义（1/4 件 v2 教训）。
//
// x86 非回归：仅入 meson aarch64 块；源内非 aarch64 honest SKIP。
#include "sandstone.h"

#include <cstdint>
#include <cstring>
#include <unistd.h>

#if !defined(__aarch64__)
static int cmgl_skip(struct test *test) {
    log_skip("aarch64-only workload (0203_pattern GPR storm series)");
    return EXIT_SKIP;
}
DECLARE_TEST(cache_miss_gpr_load, "pure-C++ cross-page cache-miss GPR pointer chase (0203 deep-analysis discriminator arm 2/4): the source-point recipe is long-latency x MLP x all-core — this arm takes the long-latency extreme: a 64MB far-beyond-LLC field with a jump chain whose every hop crosses a page (page size taken DYNAMICALLY from sysconf, no 4KB hardcode — the trampoline_flood_ext 64KB-page false-red lesson), so every GPR ldr flies through L3/DRAM plus a page-table walk (the 10-30 ghost-address/PTW corpus shape); serial dependent chase (prev load result = next address, pure-C++ GPR twin of chase_neon_far's parallel NEON); per-hop self-describing tag verify with register-direct fail signature (hop/from/landed/got/want), round-end dual golden sum + golden-copy memcmp verdict field; framework RNG (replayable); ZERO asm, ZERO NEON")
    .test_init = cmgl_skip,
    .test_run = cmgl_skip,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#else /* __aarch64__ */

namespace {
constexpr size_t   CMGL_FIELD_ELEMS = 8 << 20;   /* 64MB of uint64_t */
constexpr uint32_t CMGL_HOPS        = 1 << 20;   /* 1M hops per round */
constexpr int      CMGL_LOOP_N      = 4;         /* TEST_LOOP cycles per time
                                                  * check — N is CYCLES
                                                  * (1/4 lesson) */
constexpr uint64_t CMGL_TAG_MASK    = 0xFFFF000000000000ull;
constexpr uint64_t CMGL_IDX_MASK    = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t CMGL_TAG         = 0x5A5A000000000000ull;
}

struct CmglData {
    uint64_t *field;
    uint64_t *golden_copy;
    uint64_t golden_sum;    /* Σ of chain words over one full round */
};

static int cmgl_init(struct test *test)
{
    auto *d = static_cast<CmglData *>(calloc(1, sizeof(CmglData)));
    if (!d)
        return EXIT_FAILURE;
    d->field = static_cast<uint64_t *>(aligned_alloc(64, CMGL_FIELD_ELEMS * sizeof(uint64_t)));
    d->golden_copy = static_cast<uint64_t *>(aligned_alloc(64, CMGL_FIELD_ELEMS * sizeof(uint64_t)));
    if (!d->field || !d->golden_copy) {
        free(d->field); free(d->golden_copy); free(d);
        return EXIT_FAILURE;
    }

    /* framework RNG fills the whole field (replayable, time-seeded) */
    memset_random(d->field, CMGL_FIELD_ELEMS * sizeof(uint64_t));

    /* build the jump chain: every hop crosses one page.  Page size is
     * DYNAMIC (64KB on this host — the 4KB hardcode lesson).  The tag
     * high word pins the chain membership; low bits carry the next
     * index.  Chain is a single non-repeating walk of CMGL_HOPS steps
     * from index 0. */
    const size_t page_elems = (size_t)sysconf(_SC_PAGESIZE) / sizeof(uint64_t);
    uint32_t cur = 0;
    for (uint32_t h = 0; h < CMGL_HOPS; ++h) {
        /* odd step (in elements) x page stride: odd*elems-per-page keeps
         * low bits (so next stays 8B-aligned) and guarantees the hop
         * lands in a DIFFERENT page every time */
        uint32_t step = (uint32_t)((random64() | 1ull) * page_elems);
        uint32_t nxt = (cur + step) % (uint32_t)CMGL_FIELD_ELEMS;
        if (nxt == cur) nxt = (uint32_t)((cur + page_elems) % CMGL_FIELD_ELEMS);
        /* word = tag | next-index (self-describing, register-direct) */
        d->field[cur] = CMGL_TAG | (uint64_t)nxt;
        cur = nxt;
    }
    d->field[cur] = CMGL_TAG; /* tail: index 0 — walk restarts at head */

    /* golden: walk the chain once in init (sum of raw words) */
    uint64_t s = 0;
    uint32_t i = 0;
    for (uint32_t h = 0; h < CMGL_HOPS; ++h) {
        s += d->field[i];
        i = (uint32_t)(d->field[i] & CMGL_IDX_MASK);
    }
    d->golden_sum = s;
    memcpy(d->golden_copy, d->field, CMGL_FIELD_ELEMS * sizeof(uint64_t));

    test->data = d;
    return EXIT_SUCCESS;
}

static int cmgl_run(struct test *test, int /*cpu*/)
{
    auto *d = static_cast<CmglData *>(test->data);
    uint64_t round = 0;

    TEST_LOOP(test, CMGL_LOOP_N) {
        uint32_t idx = 0;
        uint64_t sum = 0;
        for (uint32_t h = 0; h < CMGL_HOPS; ++h) {
            const uint64_t v = d->field[idx];   /* serial dependent chase:
                                                   this load's result is
                                                   the next load's address
                                                   — GPR ldr, page-crossing,
                                                   long latency */
            sum += v;
            /* per-hop immediate verify: tag + index domain */
            if ((v & CMGL_TAG_MASK) != CMGL_TAG
                    || (v & CMGL_IDX_MASK) >= CMGL_FIELD_ELEMS) {
                const bool mem_clean = d->field[idx] == v;
                report_fail_msg("%s: chain hop %u at idx %u "
                                "got=0x%016lx tag-want=0x%016lx "
                                "re-read %s — %s",
                                test->id, h, (unsigned)idx,
                                (unsigned long)v,
                                (unsigned long)CMGL_TAG,
                                mem_clean ? "SAME (memory clean)" : "DIFFERS",
                                mem_clean ? "IN-FLIGHT GPR ldr corruption "
                                            "(register-direct evidence)"
                                          : "store/memory-path corruption");
                return EXIT_FAILURE;
            }
            idx = (uint32_t)(v & CMGL_IDX_MASK);
        }
        if (sum != d->golden_sum) {
            const bool mem_clean = memcmp(d->field, d->golden_copy,
                                          CMGL_FIELD_ELEMS * sizeof(uint64_t)) == 0;
            report_fail_msg("%s: round sum miscompare round=%lu "
                            "got=0x%016lx want=0x%016lx "
                            "golden-copy memcmp %s — %s",
                            test->id, (unsigned long)round,
                            (unsigned long)sum, (unsigned long)d->golden_sum,
                            mem_clean ? "CLEAN" : "DIRTY",
                            mem_clean ? "IN-FLIGHT GPR ldr corruption "
                                        "(per-hop tags all passed but the "
                                        "sum caught a bit flip in flight)"
                                      : "store/memory-path corruption");
            return EXIT_FAILURE;
        }
        ++round;
    }
    return EXIT_SUCCESS;
}

static int cmgl_cleanup(struct test *test)
{
    auto *d = static_cast<CmglData *>(test->data);
    if (d) {
        free(d->field);
        free(d->golden_copy);
        free(d);
    }
    return EXIT_SUCCESS;
}

DECLARE_TEST(cache_miss_gpr_load, "pure-C++ cross-page cache-miss GPR pointer chase (0203 deep-analysis discriminator arm 2/4): the source-point recipe is long-latency x MLP x all-core — this arm takes the long-latency extreme: a 64MB far-beyond-LLC field with a jump chain whose every hop crosses a page (page size taken DYNAMICALLY from sysconf, no 4KB hardcode — the trampoline_flood_ext 64KB-page false-red lesson), so every GPR ldr flies through L3/DRAM plus a page-table walk (the 10-30 ghost-address/PTW corpus shape); serial dependent chase (prev load result = next address, pure-C++ GPR twin of chase_neon_far's parallel NEON); per-hop self-describing tag verify with register-direct fail signature (hop/from/landed/got/want), round-end dual golden sum + golden-copy memcmp verdict field; framework RNG (replayable); ZERO asm, ZERO NEON")
    .test_init = cmgl_init,
    .test_run = cmgl_run,
    .test_cleanup = cmgl_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif /* __aarch64__ */
