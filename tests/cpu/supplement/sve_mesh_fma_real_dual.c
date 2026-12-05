// sve_mesh_fma_real_dual.c — gem5-fi SE 同源双内核
// (supplement_real U4/U12 引擎代表验证；0102 无 SVE 只能验 SKIP 路径)
//
// 同源关系：覆盖两文件的 SVE 计算引擎面——
// ① sve_fma_real 引擎：表驱动 svmla_f32_x vs 标量 fma 位精确金身
//   （同批 11 已验引擎的 f32 形态）；
// ② sve_mesh_real 引擎：SVE 谓词访存写读（svst1_f32/svld1_f32
//   全 VL + 逐元素校验写入值）。
// 输出：tier（VL bits/lanes）+ checksum + SDCSHIELD_FAILS=N。
//
// 用法：gem5.opt se_sve.py <binary> --vl <1|2|4|8>  (256/512/1024/2048-bit)

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <arm_sve.h>

#define N 256

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rng64(void)
{
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

int main(void)
{
    float a[N], b[N], c[N], g[N];
    for (int i = 0; i < N; ++i) {
        a[i] = (float)(int32_t)(rng64() % 2001) - 1000.0f;
        b[i] = (float)(int32_t)(rng64() % 33) - 16.0f + 0.5f;
        c[i] = (i & 3) == 0 ? 0.0f : (i & 3) == 1 ? 1.0f
             : (i & 3) == 2 ? -1.0f : a[i];
        g[i] = fmaf((double)a[i], (double)b[i], (double)c[i]);
    }

    int lanes = (int)svcntw();
    printf("tier: VL=%d bits, %d f32 lanes, table=%d\n", lanes * 128,
           lanes, N);

    int fails = 0;
    uint64_t checksum = 0;

    /* ① fma 引擎面：svmla vs 标量 fmaf 位精确。 */
    for (int base = 0; base < N; base += lanes) {
        svbool_t pg = svwhilelt_b32((uint64_t)base, (uint64_t)N);
        svfloat32_t va = svld1_f32(pg, a + base);
        svfloat32_t vb = svld1_f32(pg, b + base);
        svfloat32_t vc = svld1_f32(pg, c + base);
        svfloat32_t vd = svmla_f32_x(pg, vc, va, vb);
        float rd[32];
        svst1_f32(pg, rd, vd);
        for (int i = 0; i < lanes && base + i < N; ++i) {
            checksum ^= (uint64_t)(*(uint32_t *)&rd[i]) * 0x9E3779B9u
                        + (uint64_t)(base + i);
            if (memcmp(&rd[i], &g[base + i], 4) != 0) {
                if (fails < 3)
                    printf("FMA FAIL %d: sve=%08x scalar=%08x\n",
                           base + i, *(uint32_t *)&rd[i],
                           *(uint32_t *)&g[base + i]);
                ++fails;
            }
        }
    }

    /* ② mesh 引擎面：SVE 谓词写读（随机值写入 → 谓词读回校验）。 */
    float region[N];
    for (int base = 0; base < N; base += lanes) {
        svbool_t pg = svwhilelt_b32((uint64_t)base, (uint64_t)N);
        float vals[32];
        for (int i = 0; i < lanes && base + i < N; ++i)
            vals[i] = (float)(int32_t)(rng64() % 2001) - 1000.0f;
        svst1_f32(pg, region + base, svld1_f32(pg, vals));
        float back[32];
        svst1_f32(pg, back, svld1_f32(pg, region + base));
        for (int i = 0; i < lanes && base + i < N; ++i) {
            checksum ^= (uint64_t)(*(uint32_t *)&back[i]) + (uint64_t)i;
            if (memcmp(&back[i], &vals[i], 4) != 0) {
                if (fails < 3)
                    printf("MESH FAIL %d: w=%08x r=%08x\n", base + i,
                           *(uint32_t *)&vals[i], *(uint32_t *)&back[i]);
                ++fails;
            }
        }
    }

    printf("checksum=%016llx\n", (unsigned long long)checksum);
    printf("SDCSHIELD_FAILS=%d\n", fails);
    return fails ? 1 : 0;
}
