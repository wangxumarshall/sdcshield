/**
 * @copyright
 * Copyright 2022 Intel Corporation.
 * SPDX-License-Identifier: Apache-2.0
 *
 * @test @b adaptive_ldp_stp_0203
 * @parblock
 * Adaptive LDP/STP copy-engine SDC test with the middle-load modules and
 * the non-SIMD I/O types taken from the six 0203 CPU31 hit tests
 * (2026-12-20).  Chassis: adaptive_ldp_stp.cpp (shm wall-clock anchor,
 * fork_each_test per-child combo pick, verify round-robin, covfile,
 * combat/test modes).  adaptive_ldp_stp itself is unchanged; this test
 * adds what its consumer axis did not have:
 *
 *   axis 1  instruction kind : ldp/stp PAIRS, ldr/str singles, and a
 *            GPR kind (plain 64-bit ldp/ldr loads and stp/str stores —
 *            no SIMD register on the data path; sync_gpr_burst lineage)
 *   axis 2  load count       : 2 > 3 > 4   (as in adaptive_ldp_stp)
 *   axis 3  store count      : 2 > 3 > 4   (temp -> junk* -> dst, the
 *            compared dst is ALWAYS the last store target)
 *   axis 4  consumer (middle load):
 *            alurot  — adaptive_ldp_stp's ALU rotation, kept as the
 *                      reference arm
 *            xor2    — rw_double_read: source 0 XOR source 1
 *            shadow  — addr_shadow_chase: the slot computed from the
 *                      loaded data is compared with a slot recomputed
 *                      from a plain scalar load of the same word, then
 *                      a dependent load fetches table[slot]
 *            chase   — chase_neon_mlp_k2: two dependent-chain steps,
 *                      each step's slot comes from the value just loaded
 *            slide   — rw_l2_slide: poison the destination element with
 *                      0x5A, store, read it back and compare.
 *            On the GPR kind the fifth consumer is gprburst instead:
 *            sync_gpr_burst's burst — sum every source, then S
 *            back-to-back stores.  Its all-core barrier is NOT
 *            reproduced here.
 *
 * The slot mask is 255 and the table holds 256 16-byte entries, so a
 * dependent load can never leave the table.  Every module has a PURE
 * SCALAR golden (a2_scalar_golden — no vector instruction on that
 * path) and a runtime injection switch:
 *
 *   ADAPTIVE_LDP_STP_0203_INJ=1..5   corrupt one module (1 shadow slot,
 *                                    2 one chase step instead of two,
 *                                    3 poison the destination after the
 *                                    store train, 4 flip one bit of xor2,
 *                                    5 drop the last source of the sum);
 *                                    each MUST make the test fail
 *
 * Combo id arithmetic (id order == priority order, 135 combos):
 *   id = ((kind*3 + (loads-2))*3 + (stores-2))*5 + consumer
 *
 * Env contract: same as adaptive_ldp_stp with the ADAPTIVE_LDP_STP_0203_
 * prefix (KEY, VERIFY, COVFILE, COMBO, MODE, TEST_SLICE, INJ).
 * @endparblock
 */

#include "sandstone.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>

#if defined(__aarch64__)
#include <arm_neon.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/types.h>
#include <sys/mman.h>
#endif

#define ALD2_COMBO_COUNT 135
#define ALD2_SLICE_SECONDS 1800          /* 30min combat slice */
#define ALD2_COUNT 1024                  /* elements per buffer */
#define ALD2_BYTES (ALD2_COUNT * 16)     /* 16KB per buffer */
#define ALD2_SLOTS 256                   /* table entries; slot mask = ALD2_SLOTS - 1 */
#define ALD2_SLOT_MASK (ALD2_SLOTS - 1)
#define ALD2_POISON 0x5A5A5A5A5A5A5A5AULL

/* kind / consumer enums; combo id arithmetic (priority == id order) */
enum { A2_K_PAIR = 0, A2_K_SINGLE = 1, A2_K_GPR = 2 };
enum { A2_C_ALUROT = 0, A2_C_XOR2 = 1, A2_C_SHADOW = 2, A2_C_CHASE = 3, A2_C_BURST = 4 };

static inline void a2_combo_unpack(int id, int *kind, int *loads, int *stores, int *consumer)
{
    *consumer = id % 5; id /= 5;
    *stores = id % 3 + 2; id /= 3;
    *loads = id % 3 + 2; id /= 3;
    *kind = id;
}

static const char *a2_consumer_name(int kind, int consumer)
{
    if (kind == A2_K_GPR && consumer == A2_C_BURST)
        return "gprburst";
    switch (consumer) {
        case A2_C_ALUROT: return "alurot";
        case A2_C_XOR2:   return "xor2";
        case A2_C_SHADOW: return "shadow";
        case A2_C_CHASE:  return "chase";
        default:          return "slide";
    }
}

#if defined(__aarch64__)

/* ------------------------------------------------------------------ */
/* shm machinery (mirrors adaptive_ldp_stp)                             */
/* ------------------------------------------------------------------ */

struct A2Shm {
    struct timespec anchor;
    uint32_t ready;
    uint32_t verify_ctr;
    uint32_t sdc_flag;
};

static struct A2Shm *a2_shm_setup(void)
{
    char name[64];
    const char *key = getenv("ADAPTIVE_LDP_STP_0203_KEY");
    if (key && *key)
        snprintf(name, sizeof(name), "/adaptive_ldp_stp_0203_%s", key);
    else
        snprintf(name, sizeof(name), "/adaptive_ldp_stp_0203_ppid%ld", (long)getppid());

    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    bool creator = (fd >= 0);
    if (!creator) {
        if (errno != EEXIST)
            return nullptr;
        fd = shm_open(name, O_RDWR, 0600);
        if (fd < 0)
            return nullptr;
    }
    if (creator && ftruncate(fd, sizeof(struct A2Shm)) != 0) {
        close(fd);
        return nullptr;
    }
    auto *shm = static_cast<struct A2Shm *>(
            mmap(nullptr, sizeof(struct A2Shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    if (shm == MAP_FAILED)
        return nullptr;
    if (creator) {
        memset(shm, 0, sizeof(*shm));
        clock_gettime(CLOCK_MONOTONIC, &shm->anchor);
        __atomic_store_n(&shm->ready, 1u, __ATOMIC_RELEASE);
    } else {
        for (int i = 0; i < 200000; i++) {
            if (__atomic_load_n(&shm->ready, __ATOMIC_ACQUIRE) == 1u)
                break;
            usleep(10);
        }
    }
    return shm;
}

static int64_t a2_seconds_since(const struct timespec *anchor, struct timespec *now)
{
    clock_gettime(CLOCK_MONOTONIC, now);
    int64_t s = (int64_t)(now->tv_sec - anchor->tv_sec);
    if (now->tv_nsec < anchor->tv_nsec)
        s -= 1;
    return s < 0 ? 0 : s;
}

/* Pick this child's combo; -1 = idle. */
static int a2_pick_combo(struct A2Shm *shm, int test_mode, int test_slice)
{
    if (!shm)
        return -1;
    if (!test_mode && __atomic_load_n(&shm->sdc_flag, __ATOMIC_ACQUIRE) != 0)
        return -1;
    if (__atomic_load_n(&shm->ready, __ATOMIC_ACQUIRE) != 1u)
        return -1;
    const char *force = getenv("ADAPTIVE_LDP_STP_0203_COMBO");
    if (force != nullptr) {
        int c = atoi(force);
        if (c >= 0 && c < ALD2_COMBO_COUNT)
            return c;
    }
    if (getenv("ADAPTIVE_LDP_STP_0203_VERIFY") != nullptr) {
        uint32_t prev = __atomic_fetch_add(&shm->verify_ctr, 1u, __ATOMIC_RELAXED);
        return (int)(prev % ALD2_COMBO_COUNT);
    }
    struct timespec now;
    int64_t elapsed = a2_seconds_since(&shm->anchor, &now);
    if (test_mode) {
        int64_t idx = elapsed / test_slice;
        if (idx >= ALD2_COMBO_COUNT)
            return -1;
        return (int)idx;
    }
    int64_t idx = elapsed / ALD2_SLICE_SECONDS;
    if (idx > ALD2_COMBO_COUNT - 1)
        idx = ALD2_COMBO_COUNT - 1;
    return (int)idx;
}

static void a2_covfile_trace(int test_mode, int combo)
{
    const char *path = getenv("ADAPTIVE_LDP_STP_0203_COVFILE");
    if (!path)
        return;
    char line[160];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    char iso[32];
    strftime(iso, sizeof(iso), "%FT%T", &tm);
    snprintf(line, sizeof(line), "%s %d %s %d\n", iso, (int)getpid(),
             getenv("ADAPTIVE_LDP_STP_0203_VERIFY") ? "verify" : test_mode ? "test" : "normal",
             combo);
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0)
        return;
    (void)!write(fd, line, strlen(line));
    close(fd);
}

static void a2_combo_tag(int id, char *buf, size_t n)
{
    int kind, loads, stores, consumer;
    a2_combo_unpack(id, &kind, &loads, &stores, &consumer);
    const char *k = kind == A2_K_PAIR ? "ldp/stp" : kind == A2_K_SINGLE ? "ldr/str" : "gpr";
    snprintf(buf, n, "combo#%d %s l%d s%d %s", id, k, loads, stores,
             a2_consumer_name(kind, consumer));
}

/* ------------------------------------------------------------------ */
/* asm-pinned loads/stores                                              */
/* ------------------------------------------------------------------ */

/* SIMD pair load: two 128-bit values, post-index 32 */
static inline void a2_pair_ld(uint64x2_t &lo, uint64x2_t &hi, const uint64_t *&p)
{
    __asm__ volatile("ldp %q0, %q1, [%2], #32"
                     : "=w"(lo), "=w"(hi), "+r"(p)
                     :
                     : "memory");
}

/* SIMD single load: one 128-bit value, post-index 16 */
static inline void a2_single_ld(uint64x2_t &v, const uint64_t *&p)
{
    __asm__ volatile("ldr %q0, [%1], #16"
                     : "=w"(v), "+r"(p)
                     :
                     : "memory");
}

/* SIMD pair store: two 128-bit values to one target, post-index 32 */
static inline void a2_pair_st(uint64x2_t lo, uint64x2_t hi, uint64_t *&t)
{
    __asm__ volatile("stp %q1, %q2, [%0], #32"
                     : "+r"(t)
                     : "w"(lo), "w"(hi)
                     : "memory");
}

/* SIMD single store: one 128-bit value, post-index 16 */
static inline void a2_single_st(uint64x2_t v, uint64_t *&t)
{
    __asm__ volatile("str %q1, [%0], #16"
                     : "+r"(t)
                     : "w"(v)
                     : "memory");
}

/* dependent middle load (addr_shadow_chase / chase_neon_mlp_k2 lineage) */
static inline uint64x2_t a2_ldq_at(const uint64_t *addr)
{
    uint64x2_t res;
    __asm__ volatile("ldr %q0, [%1]" : "=w"(res) : "r"(addr) : "memory");
    return res;
}

static inline void a2_stq_at(uint64_t *addr, uint64x2_t val)
{
    __asm__ volatile("str %q1, [%0]" : : "r"(addr), "w"(val) : "memory");
}

/* non-SIMD (GPR) I/O: 64-bit pair load / store, single dependent load */
static inline void a2_gpr_ld2(uint64_t &a0, uint64_t &a1, const uint64_t *&p)
{
    __asm__ volatile("ldp %0, %1, [%2], #16"
                     : "=r"(a0), "=r"(a1), "+r"(p)
                     :
                     : "memory");
}

static inline uint64_t a2_gpr_ld(const uint64_t *addr)
{
    uint64_t res;
    __asm__ volatile("ldr %0, [%1]" : "=r"(res) : "r"(addr) : "memory");
    return res;
}

static inline void a2_gpr_st2(uint64_t r0, uint64_t r1, uint64_t *&t)
{
    __asm__ volatile("stp %1, %2, [%0], #16"
                     : "+r"(t)
                     : "r"(r0), "r"(r1)
                     : "memory");
}

/* ------------------------------------------------------------------ */
/* hot-path consumers                                                   */
/* ------------------------------------------------------------------ */

static inline uint64x2_t a2_rot4(int slot, uint64x2_t a, uint64x2_t b)
{
    switch (slot) {
        case 0:  return vaddq_u64(a, b);
        case 1:  return veorq_u64(a, b);
        case 2:  return vandq_u64(a, b);
        default: return vorrq_u64(a, b);
    }
}

static inline uint64_t a2_rot64_hot(int slot, uint64_t a, uint64_t b)
{
    switch (slot) {
        case 0:  return a + b;
        case 1:  return a ^ b;
        case 2:  return a & b;
        default: return a | b;
    }
}

/* chase: two dependent steps, each step's slot comes from word 0 of the
 * value just loaded (chase_neon_mlp_k2); inj == 2 walks only one step */
static inline uint64x2_t a2_chase(uint64x2_t start, const uint64_t *table, int inj)
{
    uint64x2_t cur = start;
    for (int step = 0; step < 2; ++step) {
        if (step == 1 && inj == 2)
            break;
        const int slot = (int)(vgetq_lane_u64(cur, 0) & ALD2_SLOT_MASK);
        cur = a2_ldq_at(table + slot * 2);
    }
    return cur;
}

/* the GPR chase follows word `lane` of each table entry */
static inline uint64_t a2_gpr_chase(uint64_t start, const uint64_t *table, int lane, int inj)
{
    uint64_t cur = start;
    for (int step = 0; step < 2; ++step) {
        if (step == 1 && inj == 2)
            break;
        const int slot = (int)(cur & ALD2_SLOT_MASK);
        cur = a2_gpr_ld(table + slot * 2 + lane);
    }
    return cur;
}

/* ------------------------------------------------------------------ */
/* scalar golden (no vector instruction on this path)                   */
/* ------------------------------------------------------------------ */

/* noinline: a call boundary cannot be vectorized across (the gate
 * disassembles a2_scalar_golden itself; see adaptive_ldp_stp) */
__attribute__((noinline)) static uint64_t a2_rot64(int slot, uint64_t a, uint64_t b)
{
    switch (slot) {
        case 0:  return a + b;
        case 1:  return a ^ b;
        case 2:  return a & b;
        default: return a | b;
    }
}

__attribute__((noinline)) static uint64_t a2_xor64(uint64_t a, uint64_t b)
{
    return a ^ b;
}

__attribute__((noinline)) static uint64_t a2_add64(uint64_t a, uint64_t b)
{
    return a + b;
}

/* scalar chase through word `lane` of each table entry: two steps */
__attribute__((noinline)) static uint64_t a2_chase64(uint64_t start, const uint64_t *table, int lane)
{
    uint64_t cur = start;
    for (int step = 0; step < 2; ++step) {
        const uint64_t slot = cur & ALD2_SLOT_MASK;
        cur = table[slot * 2 + lane];
    }
    return cur;
}

/* scalar form of the SIMD chase: the chain follows word 0; the result is
 * the whole entry that the second step loads (both words) */
__attribute__((noinline)) static void a2_chase_entry(uint64_t start, const uint64_t *table,
                                                     uint64_t *entry)
{
    uint64_t slot = start & ALD2_SLOT_MASK;
    entry[0] = table[slot * 2];
    entry[1] = table[slot * 2 + 1];
    slot = entry[0] & ALD2_SLOT_MASK;
    entry[0] = table[slot * 2];
    entry[1] = table[slot * 2 + 1];
}

/* expected = what the LAST store target must hold after one sweep */
__attribute__((noinline)) static void a2_scalar_golden(int kind, int L, int consumer,
                                                       uint64_t *const *src, const uint64_t *table,
                                                       uint64_t *expected)
{
    const bool pair = (kind == A2_K_PAIR);
    const size_t elements = pair ? ALD2_COUNT / 2 : ALD2_COUNT;
    const size_t stride = pair ? 4 : 2;

    for (size_t j = 0; j < elements; ++j) {
        const size_t w = j * stride;
        const int s1 = (int)(j % 4);
        const int s2 = (int)((j + 2) % 4);
        uint64_t r0[2];
        uint64_t r1[2];

        if (kind != A2_K_GPR) {
            /* SIMD kinds: one (single) or two (pair) 128-bit results */
            switch (consumer) {
                case A2_C_ALUROT:
                    r0[0] = src[0][w];
                    r0[1] = src[0][w + 1];
                    for (int k = 1; k < L; ++k) {
                        r0[0] = a2_rot64(s1, r0[0], src[k][w]);
                        r0[1] = a2_rot64(s1, r0[1], src[k][w + 1]);
                    }
                    if (pair) {
                        r1[0] = src[0][w + 2];
                        r1[1] = src[0][w + 3];
                        for (int k = 1; k < L; ++k) {
                            r1[0] = a2_rot64(s2, r1[0], src[k][w + 2]);
                            r1[1] = a2_rot64(s2, r1[1], src[k][w + 3]);
                        }
                    }
                    break;
                case A2_C_XOR2:
                    r0[0] = a2_xor64(src[0][w], src[1][w]);
                    r0[1] = a2_xor64(src[0][w + 1], src[1][w + 1]);
                    if (pair) {
                        r1[0] = a2_xor64(src[0][w + 2], src[1][w + 2]);
                        r1[1] = a2_xor64(src[0][w + 3], src[1][w + 3]);
                    }
                    break;
                case A2_C_SHADOW: {
                    const uint64_t slot0 = src[0][w] & ALD2_SLOT_MASK;
                    r0[0] = table[slot0 * 2];
                    r0[1] = table[slot0 * 2 + 1];
                    if (pair) {
                        const uint64_t slot1 = src[0][w + 2] & ALD2_SLOT_MASK;
                        r1[0] = table[slot1 * 2];
                        r1[1] = table[slot1 * 2 + 1];
                    }
                    break;
                }
                case A2_C_CHASE:
                    a2_chase_entry(src[0][w], table, r0);
                    if (pair)
                        a2_chase_entry(src[0][w + 2], table, r1);
                    break;
                default:
                    /* slide: source 0 passes through untouched */
                    r0[0] = src[0][w];
                    r0[1] = src[0][w + 1];
                    if (pair) {
                        r1[0] = src[0][w + 2];
                        r1[1] = src[0][w + 3];
                    }
                    break;
            }
            expected[w] = r0[0];
            expected[w + 1] = r0[1];
            if (pair) {
                expected[w + 2] = r1[0];
                expected[w + 3] = r1[1];
            }
            continue;
        }

        /* GPR kind: two 64-bit results per element */
        switch (consumer) {
            case A2_C_ALUROT:
                r0[0] = src[0][w];
                r0[1] = src[0][w + 1];
                for (int k = 1; k < L; ++k) {
                    r0[0] = a2_rot64(s1, r0[0], src[k][w]);
                    r0[1] = a2_rot64(s2, r0[1], src[k][w + 1]);
                }
                break;
            case A2_C_XOR2:
                r0[0] = a2_xor64(src[0][w], src[1][w]);
                r0[1] = a2_xor64(src[0][w + 1], src[1][w + 1]);
                break;
            case A2_C_SHADOW:
                r0[0] = table[(src[0][w] & ALD2_SLOT_MASK) * 2];
                r0[1] = table[((src[0][w + 1] & ALD2_SLOT_MASK) * 2) + 1];
                break;
            case A2_C_CHASE:
                r0[0] = a2_chase64(src[0][w], table, 0);
                r0[1] = a2_chase64(src[0][w + 1], table, 1);
                break;
            default:
                /* gprburst: sum every source */
                r0[0] = 0;
                r0[1] = 0;
                for (int k = 0; k < L; ++k) {
                    r0[0] = a2_add64(r0[0], src[k][w]);
                    r0[1] = a2_add64(r0[1], src[k][w + 1]);
                }
                break;
        }
        expected[w] = r0[0];
        expected[w + 1] = r0[1];
    }
}

/* ------------------------------------------------------------------ */
/* combo bodies: compile-time instantiation over <Kind, L, S, C>        */
/* ------------------------------------------------------------------ */

struct A2Ctx {
    struct test *test;
    int cpu;
    struct A2Shm *shm;
    int combo;
    int inj;
};

template <int Kind, int L, int S, int C>
static int a2_combo_body(struct A2Ctx *ctx)
{
    /* TEST_LOOP's first macro parameter is a positional placeholder the
     * expansion does not reference — keep the binding warning-free */
    [[maybe_unused]] auto *test = ctx->test;
    const int inj = ctx->inj;

    /* per-child buffers: L sources + S targets + expected + the chase table */
    uint64_t *srcbuf[L];
    uint64_t *tgtbuf[S];
    for (int k = 0; k < L; ++k) {
        srcbuf[k] = static_cast<uint64_t *>(aligned_alloc(32, ALD2_BYTES));
        if (!srcbuf[k]) {
            for (int m = 0; m < k; ++m)
                free(srcbuf[m]);
            report_fail_msg("adaptive_ldp_stp_0203: source buffer allocation failed");
            return EXIT_FAILURE;
        }
        memset_random(srcbuf[k], ALD2_BYTES);
    }
    for (int m = 0; m < S; ++m) {
        tgtbuf[m] = static_cast<uint64_t *>(aligned_alloc(32, ALD2_BYTES));
        if (!tgtbuf[m]) {
            for (int q = 0; q < m; ++q)
                free(tgtbuf[q]);
            for (int k = 0; k < L; ++k)
                free(srcbuf[k]);
            report_fail_msg("adaptive_ldp_stp_0203: target buffer allocation failed");
            return EXIT_FAILURE;
        }
    }
    auto *expected = static_cast<uint64_t *>(aligned_alloc(32, ALD2_BYTES));
    auto *table = static_cast<uint64_t *>(aligned_alloc(32, ALD2_SLOTS * 16));
    if (!expected || !table) {
        for (int k = 0; k < L; ++k)
            free(srcbuf[k]);
        for (int m = 0; m < S; ++m)
            free(tgtbuf[m]);
        free(expected);
        free(table);
        report_fail_msg("adaptive_ldp_stp_0203: expected/table buffer allocation failed");
        return EXIT_FAILURE;
    }
    memset_random(table, ALD2_SLOTS * 16);

    a2_scalar_golden(Kind, L, C, srcbuf, table, expected);

    char tag[64];
    a2_combo_tag(ctx->combo, tag, sizeof(tag));

    /* free every buffer; on a failure also flag the campaign */
    auto release = [&](bool failed) {
        for (int k = 0; k < L; ++k)
            free(srcbuf[k]);
        for (int m = 0; m < S; ++m)
            free(tgtbuf[m]);
        free(expected);
        free(table);
        if (failed && ctx->shm)
            __atomic_store_n(&ctx->shm->sdc_flag, 1u, __ATOMIC_RELEASE);
    };

    constexpr size_t elements = (Kind == A2_K_PAIR) ? ALD2_COUNT / 2 : ALD2_COUNT;
    constexpr int words = (Kind == A2_K_PAIR) ? 4 : 2;     /* words one store writes */
    const uint64x2_t poison = vdupq_n_u64(ALD2_POISON);
    const uint64x2_t one = vdupq_n_u64(1);

    TEST_LOOP(test, 1 << 12) {
        /* one sweep over all elements */
        const uint64_t *p[L];
        uint64_t *t[S];
        for (int k = 0; k < L; ++k)
            p[k] = srcbuf[k];
        for (int m = 0; m < S; ++m)
            t[m] = tgtbuf[m];

        for (size_t j = 0; j < elements; ++j) {
            if constexpr (Kind != A2_K_GPR) {
                uint64x2_t v[L][2];
                if constexpr (Kind == A2_K_PAIR) {
                    for (int k = 0; k < L; ++k)
                        a2_pair_ld(v[k][0], v[k][1], p[k]);
                } else {
                    for (int k = 0; k < L; ++k)
                        a2_single_ld(v[k][0], p[k]);
                }

                uint64x2_t r0 = v[0][0];
                uint64x2_t r1 = v[0][1];
                if constexpr (C == A2_C_ALUROT) {
                    const int s1 = (int)(j % 4);
                    const int s2 = (int)((j + 2) % 4);
                    for (int k = 1; k < L; ++k) {
                        r0 = a2_rot4(s1, r0, v[k][0]);
                        if constexpr (Kind == A2_K_PAIR)
                            r1 = a2_rot4(s2, r1, v[k][1]);
                    }
                } else if constexpr (C == A2_C_XOR2) {
                    /* rw_double_read: two loads merged by a byte-wise XOR */
                    r0 = veorq_u64(v[0][0], v[1][0]);
                    if constexpr (Kind == A2_K_PAIR)
                        r1 = veorq_u64(v[0][1], v[1][1]);
                    if (inj == 4)
                        r0 = veorq_u64(r0, one);
                } else if constexpr (C == A2_C_SHADOW) {
                    /* addr_shadow_chase: the slot taken from the register is
                     * compared with a slot recomputed from a plain load of
                     * the same word; only then is table[slot] loaded */
                    const size_t w = j * words;
                    int s0 = (int)(vgetq_lane_u64(v[0][0], 0) & ALD2_SLOT_MASK);
                    int s1 = (int)(vgetq_lane_u64(v[0][1], 0) & ALD2_SLOT_MASK);
                    const int sh0 = (int)(srcbuf[0][w] & ALD2_SLOT_MASK);
                    const int sh1 = (int)(srcbuf[0][w + (Kind == A2_K_PAIR ? 2 : 0)] & ALD2_SLOT_MASK);
                    if (inj == 1)
                        s0 ^= 1;
                    if (Kind == A2_K_SINGLE)
                        s1 = sh1;
                    if (s0 != sh0 || s1 != sh1) {
                        release(true);
                        report_fail_msg("adaptive_ldp_stp_0203: %s shadow mismatch at element %zu: "
                                       "slot from register %d/%d, slot from memory %d/%d",
                                       tag, j, s0, s1, sh0, sh1);
                    }
                    r0 = a2_ldq_at(table + s0 * 2);
                    if constexpr (Kind == A2_K_PAIR)
                        r1 = a2_ldq_at(table + s1 * 2);
                } else if constexpr (C == A2_C_CHASE) {
                    /* chase_neon_mlp_k2: two dependent-chain steps */
                    r0 = a2_chase(v[0][0], table, inj);
                    if constexpr (Kind == A2_K_PAIR)
                        r1 = a2_chase(v[0][1], table, inj);
                } else {
                    /* slide: source 0 passes through; poison + readback below */
                }

                if constexpr (C == A2_C_BURST) {
                    /* rw_l2_slide: poison this element's destination first */
                    a2_stq_at(t[S - 1], poison);
                    if constexpr (Kind == A2_K_PAIR)
                        a2_stq_at(t[S - 1] + 2, poison);
                }
                for (int m = 0; m < S; ++m) {
                    if constexpr (Kind == A2_K_PAIR)
                        a2_pair_st(r0, r1, t[m]);
                    else
                        a2_single_st(r0, t[m]);
                }
                if constexpr (C == A2_C_BURST) {
                    /* read the last target back and compare with what was stored */
                    uint64_t *back_addr = t[S - 1] - words;
                    if (inj == 3)
                        a2_stq_at(back_addr, poison);
                    const uint64x2_t back = a2_ldq_at(back_addr);
                    if (vgetq_lane_u64(back, 0) != vgetq_lane_u64(r0, 0)
                        || vgetq_lane_u64(back, 1) != vgetq_lane_u64(r0, 1)) {
                        release(true);
                        report_fail_msg("adaptive_ldp_stp_0203: %s slide readback mismatch at element %zu",
                                       tag, j);
                    }
                }
            } else {
                /* GPR kind: plain 64-bit loads and stores, no SIMD register */
                uint64_t a[L][2];
                for (int k = 0; k < L; ++k)
                    a2_gpr_ld2(a[k][0], a[k][1], p[k]);

                uint64_t r0 = a[0][0];
                uint64_t r1 = a[0][1];
                if constexpr (C == A2_C_ALUROT) {
                    const int s1 = (int)(j % 4);
                    const int s2 = (int)((j + 2) % 4);
                    for (int k = 1; k < L; ++k) {
                        r0 = a2_rot64_hot(s1, r0, a[k][0]);
                        r1 = a2_rot64_hot(s2, r1, a[k][1]);
                    }
                } else if constexpr (C == A2_C_XOR2) {
                    r0 = a[0][0] ^ a[1][0];
                    r1 = a[0][1] ^ a[1][1];
                    if (inj == 4)
                        r0 ^= 1;
                } else if constexpr (C == A2_C_SHADOW) {
                    const size_t w = j * 2;
                    int s0 = (int)(a[0][0] & ALD2_SLOT_MASK);
                    int s1 = (int)(a[0][1] & ALD2_SLOT_MASK);
                    const int sh0 = (int)(srcbuf[0][w] & ALD2_SLOT_MASK);
                    const int sh1 = (int)(srcbuf[0][w + 1] & ALD2_SLOT_MASK);
                    if (inj == 1)
                        s0 ^= 1;
                    if (s0 != sh0 || s1 != sh1) {
                        release(true);
                        report_fail_msg("adaptive_ldp_stp_0203: %s shadow mismatch at element %zu: "
                                       "slot from register %d/%d, slot from memory %d/%d",
                                       tag, j, s0, s1, sh0, sh1);
                    }
                    r0 = a2_gpr_ld(table + s0 * 2);
                    r1 = a2_gpr_ld(table + s1 * 2 + 1);
                } else if constexpr (C == A2_C_CHASE) {
                    r0 = a2_gpr_chase(a[0][0], table, 0, inj);
                    r1 = a2_gpr_chase(a[0][1], table, 1, inj);
                } else {
                    /* gprburst: sum every source (inj == 5 drops the last one) */
                    r0 = 0;
                    r1 = 0;
                    const int n = L - (inj == 5 ? 1 : 0);
                    for (int k = 0; k < n; ++k) {
                        r0 += a[k][0];
                        r1 += a[k][1];
                    }
                }
                for (int m = 0; m < S; ++m)
                    a2_gpr_st2(r0, r1, t[m]);
            }
        }

        /* cold path: the LAST target is the compared dst */
        if (memcmp(tgtbuf[S - 1], expected, ALD2_BYTES) != 0) {
            for (size_t i = 0; i < ALD2_BYTES / 8; ++i) {
                if (tgtbuf[S - 1][i] != expected[i]) {
                    release(true);
                    report_fail_msg("adaptive_ldp_stp_0203: %s data miscompare "
                                    "at u64 %zu: expected 0x%016lx got 0x%016lx",
                                    tag, i, (unsigned long)expected[i],
                                    (unsigned long)tgtbuf[S - 1][i]);
                }
            }
        }
    }

    release(false);
    return EXIT_SUCCESS;
}

/* the 135-entry dispatch table: id order == priority order
 * (kind > loads > stores > consumer) */
#define A2_BODY(K, L, S) \
    &a2_combo_body<K, L, S, A2_C_ALUROT>, \
    &a2_combo_body<K, L, S, A2_C_XOR2>,   \
    &a2_combo_body<K, L, S, A2_C_SHADOW>, \
    &a2_combo_body<K, L, S, A2_C_CHASE>,  \
    &a2_combo_body<K, L, S, A2_C_BURST>
#define A2_ROW(K, L) A2_BODY(K, L, 2), A2_BODY(K, L, 3), A2_BODY(K, L, 4)
#define A2_KIND(K)   A2_ROW(K, 2), A2_ROW(K, 3), A2_ROW(K, 4)

static int (*const kA2Run[ALD2_COMBO_COUNT])(struct A2Ctx *) = {
    A2_KIND(A2_K_PAIR),
    A2_KIND(A2_K_SINGLE),
    A2_KIND(A2_K_GPR),
};

/* ------------------------------------------------------------------ */
/* framework plumbing                                                  */
/* ------------------------------------------------------------------ */

struct Ald2Data {
    struct A2Shm *shm;
    int test_mode;
    int test_slice;
    int inj;
};

static int adaptive_ldp_stp_0203_init(struct test *test)
{
    auto *data = static_cast<struct Ald2Data *>(malloc(sizeof(struct Ald2Data)));
    if (!data)
        return -ENOMEM;
    data->shm = a2_shm_setup();
    if (data->shm == nullptr)
        fprintf(stderr, "adaptive_ldp_stp_0203: shm setup failed — this child "
                        "will idle (combo sweep degraded)\n");
    data->test_mode = 0;
    data->test_slice = 600;
    data->inj = 0;
    const char *mode = getenv("ADAPTIVE_LDP_STP_0203_MODE");
    if (mode != nullptr) {
        if (strcmp(mode, "test") == 0)
            data->test_mode = 1;
        else if (strcmp(mode, "combat") != 0)
            fprintf(stderr, "adaptive_ldp_stp_0203: ADAPTIVE_LDP_STP_0203_MODE must be combat|test, ignoring '%s'\n", mode);
    }
    const char *ts = getenv("ADAPTIVE_LDP_STP_0203_TEST_SLICE");
    if (ts != nullptr) {
        int v = atoi(ts);
        if (v >= 1)
            data->test_slice = v;
        else
            fprintf(stderr, "adaptive_ldp_stp_0203: ADAPTIVE_LDP_STP_0203_TEST_SLICE must be >=1 second, keeping default 600\n");
    }
    const char *inj = getenv("ADAPTIVE_LDP_STP_0203_INJ");
    if (inj != nullptr) {
        int v = atoi(inj);
        if (v >= 1 && v <= 5)
            data->inj = v;
        else
            fprintf(stderr, "adaptive_ldp_stp_0203: ADAPTIVE_LDP_STP_0203_INJ must be 1..5, ignoring '%s'\n", inj);
    }
    test->data = data;
    return EXIT_SUCCESS;
}

static int adaptive_ldp_stp_0203_run(struct test *test, int cpu)
{
    auto *data = static_cast<struct Ald2Data *>(test->data);
    int combo = a2_pick_combo(data->shm, data->test_mode, data->test_slice);
    a2_covfile_trace(data->test_mode, combo);

    if (combo < 0)
        return EXIT_SUCCESS;             /* post-SDC or survey done or shm unusable: idle */

    struct A2Ctx ctx = { test, cpu, data->shm, combo, data->inj };
    return kA2Run[combo](&ctx);
}

static int adaptive_ldp_stp_0203_cleanup(struct test *test)
{
    free(test->data);
    test->data = nullptr;
    return EXIT_SUCCESS;
}

#else  /* !__aarch64__ */

static int adaptive_ldp_stp_0203_init(struct test *test)  { (void)test; return EXIT_SUCCESS; }
static int adaptive_ldp_stp_0203_run(struct test *test, int cpu) { (void)test; (void)cpu; return EXIT_SUCCESS; }
static int adaptive_ldp_stp_0203_cleanup(struct test *test) { (void)test; return EXIT_SUCCESS; }

#endif

DECLARE_TEST(adaptive_ldp_stp_0203, "Adaptive LDP/STP copy-engine SDC test with the 0203 middle-load modules: 135-combo sweep (kind: ldp/stp pairs, ldr/str singles, then plain 64-bit GPR loads/stores > loads 2-4 > stores 2-4 > consumer: alurot / xor2 (rw_double_read) / shadow (addr_shadow_chase) / chase (chase_neon_mlp_k2) / slide (rw_l2_slide; gprburst on the GPR kind))")
    .test_init    = adaptive_ldp_stp_0203_init,
    .test_run     = adaptive_ldp_stp_0203_run,
    .test_cleanup = adaptive_ldp_stp_0203_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
