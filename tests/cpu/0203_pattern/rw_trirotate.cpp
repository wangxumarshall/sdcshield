/* SPDX-License-Identifier: Apache-2.0 */
//
// rw_trirotate — E 族 5/5：三缓冲环形轮转（A→B→C→A 环形流——
// 多目标环形交织），即时化改造版：每对拷后立即 memcmp 32B。
// 0203_pattern E5。

#include <sandstone.h>
#include <arm_neon.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>

namespace { constexpr int RWT_UNITS = 1024; }

struct RwtSt {
    uint8_t *z[3] = {nullptr, nullptr, nullptr};
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static int e5_init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0) return -ENOMEM;
    auto *st = new RwtSt();
    size_t sz = RWT_UNITS * 32;
    for (int z = 0; z < 3; ++z) {
        st->z[z] = static_cast<uint8_t *>(aligned_alloc(64, sz));
        if (!st->z[z]) {
            for (int y = 0; y < z; ++y) free(st->z[y]);
            delete st;
            return -ENOMEM;
        }
        for (size_t o = 0; o + 8 <= sz; o += 8) {
            uint64_t x = random64();
            memcpy(st->z[z] + o, &x, 8);
        }
    }
    st->ncpu = static_cast<int>(ncpu_l);
    st->rounds = new uint64_t[st->ncpu]();
    st->bad_cnt = new uint64_t[st->ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int e5_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<RwtSt *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu) return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        // 环形轮转：本轮从 z[rounds%3] 拷到 z[(rounds+1)%3]——三缓冲
        // 轮转使源与目标每轮换位（多目标环形流）。轮末比 dst==src。
        int src_z = static_cast<int>(rounds % 3);
        int dst_z = (src_z + 1) % 3;
        uint8_t *ps = st->z[src_z];
        uint8_t *pd = st->z[dst_z];
        for (int i = self_cpu; i < RWT_UNITS; i += st->ncpu) {
            uint8x16_t v0, v1;
            __asm__ volatile("ldp %q0, %q1, [%2]"
                             : "=w" (v0), "=w" (v1)
                             : "r" (ps + (size_t)i * 32)
                             : "memory");
            __asm__ volatile("stp %q0, %q1, [%2]"
                             :
                             : "w" (v0), "w" (v1),
                               "r" (pd + (size_t)i * 32)
                             : "memory");
            // 即时校验：同对内拷后立即比对（环形流逐对咬合）。
            if (memcmp(pd + (size_t)i * 32, ps + (size_t)i * 32, 32) != 0) {
                ++bad;
                report_fail_msg(
                    "rw_trirotate: round %llu unit %d z%d != z%d — the "
                    "tri-rotate ring corrupted data (cpu %d)",
                    (unsigned long long)rounds, i, dst_z, src_z, self_cpu);
                break;
            }
        }
        if (bad) break;
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int e5_finish(struct test *test)
{
    auto *st = static_cast<RwtSt *>(test->data);
    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) { tr += st->rounds[c]; tb += st->bad_cnt[c]; }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("rw_trirotate: %llu bad units survived "
                        "(rounds=%llu)", (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("rw_trirotate: no rounds at all");
        ret = EXIT_FAILURE;
    }
    for (int z = 0; z < 3; ++z) free(st->z[z]);
    delete[] st->rounds; delete[] st->bad_cnt; delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(rw_trirotate,
             "Tri-buffer rotating read-write ring (E5 of the 0203 panic "
             "five-form stress family): A to B to C to A — the copy "
             "source and destination rotate among three buffers each "
             "round (multi-target circular interleave), immediate "
             "per-pair dst-vs-src memcmp (ARM64)")
    .test_init = e5_init,
    .test_run = e5_run,
    .test_cleanup = e5_finish,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
