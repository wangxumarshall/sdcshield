// sve_fma_tail_exhaustive_dual.c — gem5-fi SE 同源双内核
// (same-source dual kernel for supplement 批次 11 SVE 路径验证；
//  0102 无 SVE，本机只能验 SKIP 路径——本内核在 gem5 SE 验证 SVE 面)
//
// 同源关系：与 tests/cpu/supplement/sve_fma_tail_exhaustive.cpp 同一
// 算法结构——操作数表（尾数翻转位 nextafter 梯度 / 进位边界 2^k /
// 次正规 DBL_MIN 邻域 / 伪随机组（xorshift——框架 RNG 不可用，固定
// 种子可复现））→ svwhilelt 分批 svmla_f64_x 全 VL → 轮末 u64 位精确
// 比对标量 fma 金身（U5 标量 FPU vs U6 SVE 乘加跨单元互检）。
// 输出：tier（VL bits/lanes）+ checksum + SDCSHIELD_FAILS=N。
//
// 用法：gem5.opt se_sve.py <binary> --vl <1|2|4>   (128/256/512-bit)

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <arm_sve.h>

#define TABLE 1024
static double A[TABLE], B[TABLE], C[TABLE];
static double RD[TABLE];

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

static double bits_d(uint64_t x)
{
    double d;
    memcpy(&d, &x, 8);
    return d;
}

static uint64_t sanitise(uint64_t x)
{
    if (((x >> 52) & 0x7ffULL) == 0x7ffULL)   // NaN/Inf 指数位：降为有限值
        x &= ~(0x7ffULL << 52);
    return x;
}

int main(void)
{
    int n = 0;

    /* ①尾数翻转位族：1.0 ± k 步 ulp 梯度。 */
    for (int k = 0; k < 64 && n < TABLE; ++k) {
        double up = 1.0, dn = 1.0;
        for (int s = 0; s < k; ++s) {
            up = nextafter(up, 2.0);
            dn = nextafter(dn, 0.0);
        }
        A[n] = up; B[n] = up; C[n] = dn;  ++n;
        A[n] = dn; B[n] = up; C[n] = -dn; ++n;
    }
    /* ②进位边界族：a+b 恰跨 2^k。 */
    for (int k = -1; k < 31 && n < TABLE; ++k) {
        double p = ldexp(1.0, k);
        double u = ldexp(1.0, DBL_MANT_DIG - 2 + k);
        A[n] = p - u; B[n] = 1.0;  C[n] = u * 0.5;   ++n;
        A[n] = p + u; B[n] = -1.0; C[n] = -u * 0.25; ++n;
    }
    /* ③次正规邻域族：DBL_MIN 及其半步邻域（FTZ 边界）。 */
    for (int k = 0; k < 32 && n < TABLE; ++k) {
        double sub = ldexp(DBL_MIN, -k - 1);
        A[n] = sub; B[n] = sub;  C[n] = sub; ++n;
        A[n] = sub; B[n] = -sub; C[n] = sub; ++n;
    }
    /* ④随机组：固定种子 xorshift（框架 RNG 在裸内核不可用）。 */
    while (n < TABLE) {
        A[n] = bits_d(sanitise(rng64()));
        B[n] = bits_d(sanitise(rng64()));
        C[n] = bits_d(sanitise(rng64()));
        ++n;
    }

    int lanes = (int)svcntd();
    printf("tier: VL=%d bits, %d f64 lanes, table=%d\n", lanes * 128, lanes, TABLE);

    /* SVE 批量计算（同源热循环：svwhilelt 分批，VL 无关）。 */
    for (uint64_t base = 0; base < TABLE; base += svcntd()) {
        svbool_t pg = svwhilelt_b64(base, (uint64_t)TABLE);
        svfloat64_t va = svld1_f64(pg, A + base);
        svfloat64_t vb = svld1_f64(pg, B + base);
        svfloat64_t vc = svld1_f64(pg, C + base);
        svfloat64_t vd = svmla_f64_x(pg, vc, va, vb);
        svst1_f64(pg, RD + base, vd);
    }

    /* 金身比对（标量 fma，位精确）+ checksum。 */
    uint64_t checksum = 0;
    int fails = 0;
    for (int i = 0; i < TABLE; ++i) {
        double ref = fma(A[i], B[i], C[i]);
        uint64_t rref, rrd;
        memcpy(&rref, &ref, 8);
        memcpy(&rrd, RD + i, 8);
        checksum ^= rrd * 0x9E3779B97F4A7C15ULL + (uint64_t)i;
        if (rref != rrd) {
            uint64_t ra, rb, rc;
            memcpy(&ra, &A[i], 8);
            memcpy(&rb, &B[i], 8);
            memcpy(&rc, &C[i], 8);
            if (fails < 3)
                printf("FAIL entry %d: a=%016llx b=%016llx c=%016llx "
                       "sve=%016llx scalar=%016llx\n",
                       i, (unsigned long long)ra, (unsigned long long)rb,
                       (unsigned long long)rc, (unsigned long long)rrd,
                       (unsigned long long)rref);
            ++fails;
        }
    }
    printf("checksum=%016llx\n", (unsigned long long)checksum);
    printf("SDCSHIELD_FAILS=%d\n", fails);
    return fails ? 1 : 0;
}
