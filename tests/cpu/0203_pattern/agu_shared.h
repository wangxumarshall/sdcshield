// agu_shared.h — A 族五件共享底盘（0203_pattern 工程）。
// A1 agu_lsl3_stream.cpp 是完整独立样板；A2-A5 引用本头（struct/init/
// finish 同构，只换 run 的 asm 钉窗）。
#ifndef AGU_SHARED_H
#define AGU_SHARED_H

#include <sandstone.h>
#include <cstdint>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

namespace agu {

constexpr int ELEMS = 8192;                 // 64KiB 元素表
constexpr uint64_t MAGIC = 0xA5D3ULL << 48;

struct State {
    uint64_t *elem = nullptr;
    uint32_t *idx = nullptr;
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
};

static inline uint64_t tag(uint32_t idx, uint32_t gen)
{
    return MAGIC | (uint64_t(gen) << 20) | idx;
}

static inline int init(struct test *test)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new State();
    st->elem = static_cast<uint64_t *>(aligned_alloc(64,
        sizeof(uint64_t) * ELEMS));
    st->idx = static_cast<uint32_t *>(aligned_alloc(64,
        sizeof(uint32_t) * ELEMS));
    if (!st->elem || !st->idx) {
        free(st->elem); free(st->idx); delete st;
        return -ENOMEM;
    }
    for (int i = 0; i < ELEMS; ++i) {
        st->elem[i] = tag(static_cast<uint32_t>(i), 0);
        st->idx[i] = static_cast<uint32_t>(i);
    }
    for (int i = ELEMS - 1; i > 0; --i) {
        int j = (int)(random64() % (uint64_t)(i + 1));
        uint32_t t = st->idx[i];
        st->idx[i] = st->idx[j];
        st->idx[j] = t;
    }
    st->ncpu = ncpu;
    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static inline int finish(struct test *test, const char *id)
{
    auto *st = static_cast<State *>(test->data);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("%s: %llu bad reads survived to cleanup "
                        "(rounds=%llu)", id, (unsigned long long)tb,
                        (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("%s: no rounds at all", id);
        ret = EXIT_FAILURE;
    }

    free(st->elem);
    free(st->idx);
    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

} // namespace agu

#endif
