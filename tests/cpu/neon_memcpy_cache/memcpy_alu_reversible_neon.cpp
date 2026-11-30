/*  memcpy_alu_reversible_neon.cpp — 可逆 ALU 变换 × 复制因果链件（2026-11-30 用户规格：
 *  "复制前添加轮换 ALU 负载——对 NEON 类型的原始数据直接 ALU 计算，然后再算回去，
 *  最后再复制两次，对比这两次的复制值是否都正确"）。
 *
 *  设计核心（与仓内现有件的差异化）：
 *   - 数学恒等式当金身：f⁻¹(f(x)) == x 自验证，把 ALU 通路（RF + vector 执行单元）
 *     与复制通路（LSU load/store）串成一条因果链，覆盖"寄存器→store 数据面"交接
 *     （179 已确证故障类 / 0203 病核候选嫌疑面）。
 *   - 正逆变换走不同操作路径（防对称错误抵消：固定性错误无法在 f 与 f⁻¹ 间侥幸抵消）。
 *   - 四模式轮换（用户"轮换 ALU 负载"）：每轮换一种 eor/rev64/add/ror/mul 车道复合链。
 *   - 三点分层归因（寄存器直出报文）：点1 正变换路 / 点2 逆变换路 / 点3 复制路
 *     （双臂：单臂坏=瞬态 load 在途类，双臂同位坏=源末端坏）。
 *   - 抗编译器折叠：点1 memcmp（外部调用）强制 v 落内存，点2 从内存重新 load——
 *     f·f⁻¹ 无法被优化折叠成恒等空操作；objdump 门另行实证。
 *
 *  BETA 起步；验证门：build 零警告 + objdump 门（三段连续序列实证）+ 注入自测
 *  （三点各注入看红 + 归因字段核对）+ --quality=-1 全核/-n 1 双档 + 占空比门
 *  （单轮 256×(变换+逆变换) + 2×256 拷贝向量 ≈ 数千指令，condition 开销占比可忽略）。
 */
#include <sandstone.h>
#include "arm_add_neon_copy.h"
using arm_add_neon::neon_copy;
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr size_t BLOCK_SIZE = 4096;          /* 4KB：L1 驻留近核域 */
static constexpr size_t NVE = BLOCK_SIZE / 16;      /* 256 个 uint32x4 向量 */
static constexpr unsigned NMODE = 4;                /* ALU 轮换模式数 */

namespace { /* ODR 防护（同目录同名符号风险） */

/* 32 位奇数的模 2^32 乘法逆（牛顿迭代） */
static inline uint32_t mulinv32(uint32_t x) {
    uint32_t y = x;            /* 初始猜测：x*x ≡ 1 (mod 8) 对奇数成立 */
    for (int i = 0; i < 4; ++i)
        y *= 2u - x * y;       /* y_{n+1} = y_n*(2 - x*y_n)，精度每轮翻倍 */
    return y;
}

/* 32 位车道循环右/左移（NEON 无向量 ROR 指令，移位+组合实现） */
static inline uint32x4_t ror4(uint32x4_t x, unsigned r) {
    return vorrq_u32(vshrq_n_u32(x, r), vshlq_n_u32(x, 32 - r));
}
static inline uint32x4_t rol4(uint32x4_t x, unsigned r) {
    return vorrq_u32(vshlq_n_u32(x, r), vshrq_n_u32(x, 32 - r));
}

struct Mode { uint32_t k1, k2, k4, k4inv; unsigned r; };

/* 正变换 f（各模式指令链不同，全部向量 ALU） */
static inline uint32x4_t f_fwd(const Mode &m, uint32x4_t x, unsigned mid) {
    uint32x4_t k1v = vdupq_n_u32(m.k1);
    switch (mid) {
    case 0: return vrev64q_u32(veorq_u32(x, k1v));                    /* [eor][rev64] */
    case 1: return ror4(vaddq_u32(x, vdupq_n_u32(m.k2)), m.r);        /* [add][ror]  */
    case 2: return vmulq_n_u32(veorq_u32(x, k1v), m.k4);              /* [eor][mul]  */
    default:return veorq_u32(vaddq_u32(ror4(x, m.r), vdupq_n_u32(m.k2)),
                             vdupq_n_u32(m.k1));                       /* [ror][add][eor] */
    }
}
/* 逆变换 f⁻¹（操作序列与 f 反序且电路不同——防对称抵消） */
static inline uint32x4_t f_inv(const Mode &m, uint32x4_t x, unsigned mid) {
    uint32x4_t k1v = vdupq_n_u32(m.k1);
    switch (mid) {
    case 0: return veorq_u32(vrev64q_u32(x), k1v);                    /* [rev64][eor] */
    case 1: return vsubq_u32(rol4(x, m.r), vdupq_n_u32(m.k2));        /* [rol][sub]  */
    case 2: return veorq_u32(vmulq_n_u32(x, m.k4inv), k1v);           /* [mulinv][eor] */
    default:return rol4(vsubq_u32(veorq_u32(x, k1v), vdupq_n_u32(m.k2)), m.r);
                                                                       /* [eor][sub][rol] */
    }
}

} /* namespace */

static int memcpy_alu_reversible_init(struct test *test) {
    (void)test;
    return EXIT_SUCCESS;
}

static int memcpy_alu_reversible_run(struct test *test, int cpu) {
    (void)cpu;
    static const Mode MODES[NMODE] = {
        { 0x9E3779B9u, 0x85EBCA77u, 0xC2B2AE3Du, mulinv32(0xC2B2AE3Du),  7 },
        { 0x27D4EB2Fu, 0x165667B1u, 0xD3A2646Cu, mulinv32(0xD3A2646Cu), 11 },
        { 0x85EBCA77u, 0x9E3779B9u, 0x27D4EB2Fu, mulinv32(0x27D4EB2Fu), 13 },
        { 0xC2B2AE3Du, 0x165667B1u, 0x85EBCA77u, mulinv32(0x85EBCA77u),  5 },
    };

    std::vector<uint8_t> src(BLOCK_SIZE), v(BLOCK_SIZE);
    std::vector<uint8_t> dst1(BLOCK_SIZE), dst2(BLOCK_SIZE);
    std::vector<uint8_t> golden_mid(NMODE * BLOCK_SIZE);
    auto word32 = []() { return (uint32_t)(random64() >> 32); };

    /* 每线程独立随机源 + 变换态金身（init 一次，轮内只读） */
    for (size_t i = 0; i < BLOCK_SIZE / 4; ++i)
        reinterpret_cast<uint32_t *>(src.data())[i] = word32();
    for (unsigned mid = 0; mid < NMODE; ++mid)
        for (size_t i = 0; i < NVE; ++i) {
            uint32x4_t x = vld1q_u32(reinterpret_cast<uint32_t *>(src.data()) + 4 * i);
            vst1q_u32(reinterpret_cast<uint32_t *>(golden_mid.data() + mid * BLOCK_SIZE) + 4 * i,
                      f_fwd(MODES[mid], x, mid));
        }

    size_t round = 0;
    do {
        unsigned mid = round % NMODE;
        uint32_t *vp = reinterpret_cast<uint32_t *>(v.data());
        const uint32_t *sp = reinterpret_cast<const uint32_t *>(src.data());
        const uint32_t *gm = reinterpret_cast<const uint32_t *>(golden_mid.data() + mid * BLOCK_SIZE);

        /* 点1：正变换路（ALU/RF） */
        for (size_t i = 0; i < NVE; ++i)
            vst1q_u32(vp + 4 * i, f_fwd(MODES[mid], vld1q_u32(sp + 4 * i), mid));
        if (memcmp(v.data(), gm, BLOCK_SIZE) != 0) {
            for (size_t i = 0; i < BLOCK_SIZE / 4; ++i)
                if (vp[i] != gm[i]) {
                    const uint32_t *gv = gm + i - (i % 4);
                    report_fail_msg("%s: fwd-transform mismatch round=%zu mode=%u lane=%zu "
                                     "got=0x%08x want=0x%08x (ALU/RF path)",
                                     test->id, round, mid, i, vp[i], gm[i]);
                    (void)gv; break;
                }
            return EXIT_FAILURE;
        }

        /* 点2：逆变换路（memcmp 外部调用强制 v 落内存后重新 load——f·f⁻¹ 不可折叠） */
        for (size_t i = 0; i < NVE; ++i)
            vst1q_u32(vp + 4 * i, f_inv(MODES[mid], vld1q_u32(vp + 4 * i), mid));
        if (memcmp(v.data(), src.data(), BLOCK_SIZE) != 0) {
            for (size_t i = 0; i < BLOCK_SIZE / 4; ++i)
                if (vp[i] != sp[i]) {
                    report_fail_msg("%s: inv-transform mismatch round=%zu mode=%u lane=%zu "
                                     "got=0x%08x want=0x%08x (identity f^-1(f(x))!=x broken)",
                                     test->id, round, mid, i, vp[i], sp[i]);
                    break;
                }
            return EXIT_FAILURE;
        }

        /* 点3：复制路双臂（单臂坏=瞬态 load 在途类；双臂同位坏=源末端） */
        neon_copy(dst1.data(), v.data(), BLOCK_SIZE);
        neon_copy(dst2.data(), v.data(), BLOCK_SIZE);
        bool bad1 = memcmp(dst1.data(), src.data(), BLOCK_SIZE) != 0;
        bool bad2 = memcmp(dst2.data(), src.data(), BLOCK_SIZE) != 0;
        if (bad1 || bad2) {
            const char *arm = bad1 && bad2 ? "BOTH" : (bad1 ? "dst1-only(transient-load?)" : "dst2-only(transient-load?)");
            for (size_t i = 0; i < BLOCK_SIZE; ++i)
                if (dst1.data()[i] != src.data()[i] || dst2.data()[i] != src.data()[i]) {
                    report_fail_msg("%s: copy mismatch round=%zu mode=%u byte=%zu arm=%s "
                                     "dst1=0x%02x dst2=0x%02x want=0x%02x",
                                     test->id, round, mid, i, arm,
                                     dst1.data()[i], dst2.data()[i], src.data()[i]);
                    break;
                }
            return EXIT_FAILURE;
        }

        ++round;
    } while (test_time_condition(test));

    return EXIT_SUCCESS;
}

static int memcpy_alu_reversible_finish(struct test *test) {
    (void)test;
    return EXIT_SUCCESS;
}

DECLARE_TEST(memcpy_alu_reversible_neon, "Reversible ALU transform x double-copy causal chain (NEON): rotate 4 ALU modes over the source (eor/rev64/add/ror/mul lanes, fwd and inverse use different op sequences to defeat symmetric-error cancellation), then copy twice and verify both against golden — 3-point layered attribution: fwd-transform / inverse identity / copy path (single-arm fail = transient load, both-arm = source-end)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = memcpy_alu_reversible_init,
    .test_run = memcpy_alu_reversible_run,
    .test_cleanup = memcpy_alu_reversible_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
