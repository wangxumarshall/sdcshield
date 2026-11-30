/*  memcpy_alu_flush_quad_neon.cpp — 计算-恢复-冲刷-四臂复制中继件（2026-11-30 用户规格：
 *  "先复制一次 + 轮换计算一次 + 轮换计算恢复 + 冲刷 + 复制三次，对比这四次的值是否
 *  还原值相同"）。
 *
 *  与 memcpy_alu_reversible_neon 的增量（三轴合体）：
 *   - 冲刷轴（memcpy_shuffle 谱系）：恢复之后、三次复制之前，dc civac 冲刷 v 与三个
 *     目的地的随机缓存行——三次复制被迫走 miss/重填路（在途 load 损坏的暴露窗）；
 *   - 四臂复制：dst0（冲刷前的纯拷贝对照臂）+ dst1/2/3（冲刷后三臂）；
 *   - 五点分层归因（寄存器直出）：
 *       点1 dst0==golden_src        —— 纯拷贝对照臂（无冲刷条件）
 *       点2 v==golden_mid[M]        —— 正变换路（ALU/RF）
 *       点3 v==golden_src           —— 恒等式 f⁻¹(f(x))==x（逆变换）
 *       点4 dst1/2/3==golden_src    —— 冲刷后复制路：单臂坏=miss 重填在途瞬态；
 *                                      三臂同位坏=冲刷窗口数据污染/写回路
 *       点4 复核 dst0               —— 校验后静默损坏面
 *   - 归因矩阵跨点组合：点1 坏而点4 好=首拷贝路；点3 过而点4 三臂同位坏=冲刷引入。
 *
 *  BETA；验证门全套：build 零警告 / 会绿占空比 / 注入会红 / objdump 门（四段序列实证，
 *  防折叠）。
 */
#include <sandstone.h>
#include "arm_add_neon_copy.h"
using arm_add_neon::neon_copy;
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr size_t BLOCK_SIZE = 4096;
static constexpr size_t NVE = BLOCK_SIZE / 16;
static constexpr unsigned NMODE = 4;

/* ARM64 数据缓存行 clean+invalidate（同 memcpy_shuffle_neon 谱系） */
static inline void dc_civac(void *addr) {
    __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
}
static inline void dsb_sy() {
    __asm__ volatile("dsb sy" ::: "memory");
}

namespace { /* ODR 防护 */

static inline uint32_t mulinv32(uint32_t x) {
    uint32_t y = x;
    for (int i = 0; i < 4; ++i) y *= 2u - x * y;
    return y;
}
static inline uint32x4_t ror4(uint32x4_t x, unsigned r) {
    return vorrq_u32(vshrq_n_u32(x, r), vshlq_n_u32(x, 32 - r));
}
static inline uint32x4_t rol4(uint32x4_t x, unsigned r) {
    return vorrq_u32(vshlq_n_u32(x, r), vshrq_n_u32(x, 32 - r));
}

struct Mode { uint32_t k1, k2, k4, k4inv; unsigned r; };

static inline uint32x4_t f_fwd(const Mode &m, uint32x4_t x, unsigned mid) {
    uint32x4_t k1v = vdupq_n_u32(m.k1);
    switch (mid) {
    case 0:  return vrev64q_u32(veorq_u32(x, k1v));
    case 1:  return ror4(vaddq_u32(x, vdupq_n_u32(m.k2)), m.r);
    case 2:  return vmulq_n_u32(veorq_u32(x, k1v), m.k4);
    default: return veorq_u32(vaddq_u32(ror4(x, m.r), vdupq_n_u32(m.k2)), k1v);
    }
}
static inline uint32x4_t f_inv(const Mode &m, uint32x4_t x, unsigned mid) {
    uint32x4_t k1v = vdupq_n_u32(m.k1);
    switch (mid) {
    case 0:  return veorq_u32(vrev64q_u32(x), k1v);
    case 1:  return vsubq_u32(rol4(x, m.r), vdupq_n_u32(m.k2));
    case 2:  return veorq_u32(vmulq_n_u32(x, m.k4inv), k1v);
    default: return rol4(vsubq_u32(veorq_u32(x, k1v), vdupq_n_u32(m.k2)), m.r);
    }
}

} /* namespace */

static int memcpy_alu_flush_quad_init(struct test *test) { (void)test; return EXIT_SUCCESS; }

static int memcpy_alu_flush_quad_run(struct test *test, int cpu) {
    (void)cpu;
    static const Mode MODES[NMODE] = {
        { 0x9E3779B9u, 0x85EBCA77u, 0xC2B2AE3Du, mulinv32(0xC2B2AE3Du),  7 },
        { 0x27D4EB2Fu, 0x165667B1u, 0xD3A2646Cu, mulinv32(0xD3A2646Cu), 11 },
        { 0x85EBCA77u, 0x9E3779B9u, 0x27D4EB2Fu, mulinv32(0x27D4EB2Fu), 13 },
        { 0xC2B2AE3Du, 0x165667B1u, 0x85EBCA77u, mulinv32(0x85EBCA77u),  5 },
    };

    std::vector<uint8_t> src(BLOCK_SIZE), v(BLOCK_SIZE);
    std::vector<uint8_t> dst0(BLOCK_SIZE), dst1(BLOCK_SIZE), dst2(BLOCK_SIZE), dst3(BLOCK_SIZE);
    std::vector<uint8_t> golden_mid(NMODE * BLOCK_SIZE);
    uint8_t *D[4] = { dst0.data(), dst1.data(), dst2.data(), dst3.data() };
    auto word32 = []() { return (uint32_t)(random64() >> 32); };
    auto line_off = []() { return (size_t)(random64() % (BLOCK_SIZE / 64)) * 64; };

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

        /* ① 复制一次（冲刷前的纯拷贝对照臂）—— 点1 */
        neon_copy(dst0.data(), src.data(), BLOCK_SIZE);
        if (memcmp(dst0.data(), src.data(), BLOCK_SIZE) != 0) {
            for (size_t i = 0; i < BLOCK_SIZE; ++i)
                if (dst0.data()[i] != src.data()[i]) {
                    report_fail_msg("%s: pre-flush copy arm mismatch round=%zu mode=%u byte=%zu "
                                     "dst0=0x%02x want=0x%02x (clean-copy path)",
                                     test->id, round, mid, i, dst0.data()[i], src.data()[i]);
                    break;
                }
            return EXIT_FAILURE;
        }

        /* ② 轮换计算一次 —— 点2（正变换路） */
        for (size_t i = 0; i < NVE; ++i)
            vst1q_u32(vp + 4 * i, f_fwd(MODES[mid], vld1q_u32(sp + 4 * i), mid));
        if (memcmp(v.data(), gm, BLOCK_SIZE) != 0) {
            for (size_t i = 0; i < BLOCK_SIZE / 4; ++i)
                if (vp[i] != gm[i]) {
                    report_fail_msg("%s: fwd-transform mismatch round=%zu mode=%u lane=%zu "
                                     "got=0x%08x want=0x%08x (ALU/RF path)",
                                     test->id, round, mid, i, vp[i], gm[i]);
                    break;
                }
            return EXIT_FAILURE;
        }

        /* ③ 轮换计算恢复 —— 点3（恒等式） */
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

        /* ④ 冲刷：v 两随机行 + 三个目的地各一随机行，dsb 排空（shuffle 谱系干扰注入） */
        dc_civac(v.data() + line_off());
        dc_civac(v.data() + line_off());
        dc_civac(dst1.data() + line_off());
        dc_civac(dst2.data() + line_off());
        dc_civac(dst3.data() + line_off());
        dsb_sy();

        /* ⑤ 复制三次（冲刷后的重填路） */
        neon_copy(dst1.data(), v.data(), BLOCK_SIZE);
        neon_copy(dst2.data(), v.data(), BLOCK_SIZE);
        neon_copy(dst3.data(), v.data(), BLOCK_SIZE);

        /* ⑥ 四臂对比（点4：dst1/2/3 对金身 + 互比 + 复核 dst0 静默损坏面） */
        unsigned arms_bad = 0;
        for (unsigned a = 1; a <= 3; ++a)
            if (memcmp(D[a], src.data(), BLOCK_SIZE) != 0) arms_bad |= (1u << a);
        bool dst0_still = memcmp(dst0.data(), src.data(), BLOCK_SIZE) == 0;
        if (arms_bad || !dst0_still) {
            char ab[32] = "";
            if (!dst0_still) strncat(ab, "dst0(silent-after-check) ", sizeof(ab) - strlen(ab) - 1);
            for (unsigned a = 1; a <= 3; ++a)
                if (arms_bad & (1u << a)) { char t[10]; snprintf(t, sizeof t, "dst%u ", a); strncat(ab, t, sizeof(ab) - strlen(ab) - 1); }
            for (size_t i = 0; i < BLOCK_SIZE; ++i)
                if (dst0.data()[i] != src.data()[i] || dst1.data()[i] != src.data()[i] ||
                    dst2.data()[i] != src.data()[i] || dst3.data()[i] != src.data()[i]) {
                    report_fail_msg("%s: quad-copy mismatch round=%zu mode=%u byte=%zu arms=[%s] "
                                     "dst0=0x%02x dst1=0x%02x dst2=0x%02x dst3=0x%02x want=0x%02x "
                                     "(single-arm=post-flush refill transient; multi-arm=flush-window "
                                     "corruption)",
                                     test->id, round, mid, i, ab,
                                     dst0.data()[i], dst1.data()[i], dst2.data()[i], dst3.data()[i],
                                     src.data()[i]);
                    break;
                }
            return EXIT_FAILURE;
        }

        ++round;
    } while (test_time_condition(test));

    return EXIT_SUCCESS;
}

static int memcpy_alu_flush_quad_finish(struct test *test) { (void)test; return EXIT_SUCCESS; }

DECLARE_TEST(memcpy_alu_flush_quad_neon, "Copy-once then ALU-rotate transform + inverse + dc-civac flush + copy-three-times quad relay (NEON): 4 copies verified against the recovered identity value — 5-point attribution incl. pre-flush clean-copy arm, transform/inverse identity, post-flush triple copy (single-arm = refill transient, multi-arm = flush-window corruption)")
    .groups = DECLARE_TEST_GROUPS(&group_math),
    .test_init = memcpy_alu_flush_quad_init,
    .test_run = memcpy_alu_flush_quad_run,
    .test_cleanup = memcpy_alu_flush_quad_finish,
    .fracture_loop_count = -1,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
