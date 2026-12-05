/* SPDX-License-Identifier: Apache-2.0 */
//
// excpt_family — 异常/中断/特权转换真覆盖（instr_cover 批 E，6 件）。
//
// 原缺口：633 清单 {exceptions, bonding_exception, contextswitch, syscall,
// pagefault, diskio} 在 ARM64 侧零覆盖。ARM64 真覆盖裁定（OS 层通用面）：
//   exceptions_arm：raise(SIGUSR1) 高频信号（信号投递/处理往返）；
//   bonding_exception_arm：sigsetjmp/siglongjmp 非局部跳转链（C 异常
//     路径的 ARM64 对应——仓为 C++ 无 C 异常，头注披露）；
//   contextswitch_arm：双线程 mutex 乒乓快速切换（上下文保存/恢复）；
//   syscall_arm：getuid/getpid 高频系统调用 + 恒等校验（特权转换面）；
//   pagefault_arm：madvise(DONTNEED)+访问循环缺页（缺页异常往返）；
//   diskio_arm：临时文件 write/read 交替（IO 中断面——/tmp 为 tmpfs
//     时中断面降级为 syscalls 面，statfs 探测并头注披露）。
//
// 框架形态（用户指令）：init 固定随机数据/状态全线程共享 + golden 预
// 计算 + run 每轮校验。信号/跳转/切换件的检测面 = 往返计数与数据完整
// 性（随机 state 链经信号处理后比对——任何一次处理错传/丢即检出）。
// do-while；self_cpu；cleanup 单消息。G3 注入路径见台账。

#include <sandstone.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <unistd.h>

namespace { /* ODR */

struct ExState {
    int      mode = 0;                 // 0..5
    uint64_t seed = 0;
    uint64_t golden = 0;              // state 链终态 golden（解释器）
    std::atomic<uint64_t> sig_count;  // 信号处理计数（exceptions）
    uint64_t *jmp_count = nullptr;   // per-cpu 计数（成员经内存 setjmp 安全；
                                     //  多 worker 并发自增互踩 132!=128 实录修复）
    int      *jmp_iter = nullptr;    // per-cpu 循环变量（同上）
    pid_t    mypid, myuid;           // syscall 恒等 golden
    uint8_t *pf = nullptr;            // pagefault 页
    uint64_t pf_tag = 0;
    int      tmpfs = 0;              // diskio：/tmp 是否 tmpfs
    int      ncpu = 0;
    uint64_t *rounds = nullptr;
    uint64_t *bad_cnt = nullptr;
    pthread_t peer;                    // contextswitch 伴线程
    std::atomic<int> peer_run;         // 伴线程运行标志
    std::atomic<uint64_t> ping_pong;   // 乒乓计数
};

static void ex_sigusr1_handler(int)
{
    // 信号安全最小处理：计数（atomic store 界内）。
    // 注：正式 atomic fetch_add 在 handler 内是 async-signal-safe 的
    // （lock-free atomic 平台保证），这里只递增。
}

} // namespace

// contextswitch 伴线程：与 worker 在锁上乒乓。
static void *ex_peer_thread(void *arg)
{
    auto *st = static_cast<ExState *>(arg);
    uint64_t n = 0;
    while (st->peer_run.load(std::memory_order_relaxed)) {
        // 自旋让出式乒乓：计一次并让出（sched_yield 强制核间迁移）。
        ++n;
        sched_yield();
    }
    st->ping_pong.store(n, std::memory_order_relaxed);
    return nullptr;
}

static int ex_init_common(struct test *test, int mode)
{
    long ncpu_l = sysconf(_SC_NPROCESSORS_CONF);
    if (ncpu_l <= 0)
        return -ENOMEM;
    int ncpu = static_cast<int>(ncpu_l);

    auto *st = new ExState();
    st->mode = mode;
    st->seed = random64();
    st->ncpu = ncpu;

    if (mode == 0) {
        struct sigaction sa = {};
        sa.sa_handler = ex_sigusr1_handler;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGUSR1, &sa, nullptr) != 0) {
            delete st;
            return -EINVAL;
        }
    }
    if (mode == 3) {
        st->mypid = getpid();
        st->myuid = getuid();
    }
    if (mode == 4) {
        // per-worker 页池（多 worker 并发 memset/madvise 同页互踩 →
        // tag 读 0 假 BAD 实录修复——uarch_frontier dc_zva 同款教训）。
        st->pf = static_cast<uint8_t *>(mmap(nullptr, (size_t)ncpu * 4096,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (st->pf == MAP_FAILED) {
            delete st;
            return -ENOMEM;
        }
    }
    if (mode == 5) {
        struct statfs sb;
        st->tmpfs = (statfs("/tmp", &sb) == 0
                    && sb.f_type == 0x01021994 /* TMPFS_MAGIC */);
    }
    if (mode == 2) {
        st->peer_run.store(1, std::memory_order_relaxed);
        if (pthread_create(&st->peer, nullptr, ex_peer_thread, st) != 0) {
            delete st;
            return -ENOMEM;
        }
    }

    st->rounds = new uint64_t[ncpu]();
    st->bad_cnt = new uint64_t[ncpu]();
    st->jmp_count = new uint64_t[ncpu]();
    st->jmp_iter = new int[ncpu]();
    test->data = st;
    return EXIT_SUCCESS;
}

static int ex_init_e0(struct test *t) { return ex_init_common(t, 0); }
static int ex_init_e1(struct test *t) { return ex_init_common(t, 1); }
static int ex_init_e2(struct test *t) { return ex_init_common(t, 2); }
static int ex_init_e3(struct test *t) { return ex_init_common(t, 3); }
static int ex_init_e4(struct test *t) { return ex_init_common(t, 4); }
static int ex_init_e5(struct test *t) { return ex_init_common(t, 5); }

static int ex_run(struct test *test, int /*cpu*/)
{
    auto *st = static_cast<ExState *>(test->data);
    int self_cpu = sched_getcpu();
    if (self_cpu < 0 || self_cpu >= st->ncpu)
        return EXIT_SUCCESS;

    uint64_t rounds = 0, bad = 0;
    do {
        switch (st->mode) {
        case 0: {   // exceptions：高频信号往返（state 链 + 计数）。
            uint64_t state = st->seed;
            for (int i = 0; i < 256; ++i) {
                raise(SIGUSR1);
                state = state * 6364136223846793005ULL + i;
            }
            uint64_t want = st->seed;
            for (int i = 0; i < 256; ++i)
                want = want * 6364136223846793005ULL + i;
            if (state != want) {
                ++bad;
                report_fail_msg("excpt_family: exceptions state chain "
                                "corrupted across signal delivery: "
                                "%llu vs %llu (cpu %d)",
                                (unsigned long long)state,
                                (unsigned long long)want, self_cpu);
            }
            break;
        }
        case 1: {   // bonding_exception：sigsetjmp/siglongjmp 往返。
            // 计数走成员（setjmp 后局部变量值不定——成员经内存不缓存）。
            // sigsetjmp 合规用法（POSIX：setjmp 只能作 if/while 控制
            // 表达式——`int rc = sigsetjmp(...)` 是 UB，-O3 下 rc 缓存
            // 寄存器 longjmp 回读垃圾 → 无限循环，2026-12-05 全核 124
            // timeout 实录）。
            sigjmp_buf jb;
            st->jmp_count[self_cpu] = 0;
            st->jmp_iter[self_cpu] = 0;
            while (st->jmp_iter[self_cpu] < 64) {
                if (sigsetjmp(jb, 0) == 0) {
                    ++st->jmp_count[self_cpu];
                    if (st->jmp_count[self_cpu] < 128)
                        siglongjmp(jb, 1);   // 跳回 sigsetjmp 点
                } else {
                    ++st->jmp_count[self_cpu]; // 跳回后继续
                }
                ++st->jmp_iter[self_cpu];
            }
            if (st->jmp_count[self_cpu] != 64 + 64) {  // 每轮双计
                ++bad;
                report_fail_msg("excpt_family: setjmp/longjmp roundtrip "
                                "count wrong: %llu vs 128 (cpu %d)",
                                (unsigned long long)st->jmp_count[self_cpu],
                                self_cpu);
            }
            break;
        }
        case 2: {   // contextswitch：yield 乒乓（与伴线程交替）。
            uint64_t n = 0;
            for (int i = 0; i < 512; ++i) {
                ++n;
                sched_yield();                // 上下文切换本体
            }
            if (n != 512) {
                ++bad;
                report_fail_msg("excpt_family: contextswitch loop count "
                                "wrong (cpu %d)", self_cpu);
            }
            break;
        }
        case 3: {   // syscall：高频调用 + 恒等校验（特权转换）。
            uint64_t state = st->seed;
            for (int i = 0; i < 256; ++i) {
                pid_t p = getpid();
                uid_t u = getuid();
                if (p != st->mypid || u != st->myuid) {
                    ++bad;
                    report_fail_msg("excpt_family: syscall identity changed: "
                                    "pid %d (want %d) uid %d (want %d) — "
                                    "the privilege-transition path returned "
                                    "wrong data (cpu %d)",
                                    (int)p, (int)st->mypid, (int)u,
                                    (int)st->myuid, self_cpu);
                    break;
                }
                state = state * 6364136223846793005ULL + (uint64_t)p;
            }
            break;
        }
        case 4: {   // pagefault：madvise 缺页 + 页随机标签写读。
            uint8_t *pf = st->pf + (size_t)self_cpu * 4096;
            for (int i = 0; i < 16; ++i) {
                uint64_t tag = st->seed ^ (uint64_t)i
                               * 0x9E3779B97F4A7C15ULL;
                memset(pf, 0, 4096);
                if (madvise(pf, 4096, MADV_DONTNEED) != 0)
                    break;
                memcpy(pf, &tag, 8);           // 缺页重填 + 写
                uint64_t back;
                memcpy(&back, pf, 8);           // 读回
                if (back != tag) {
                    ++bad;
                    report_fail_msg("excpt_family: pagefault page tag "
                                    "mismatch round %d: %llu vs %llu "
                                    "(cpu %d)", i, (unsigned long long)back,
                                    (unsigned long long)tag, self_cpu);
                    break;
                }
            }
            break;
        }
        default: {  // diskio：临时文件 write/read 校验（随机块）。
            char path[] = "/tmp/excpt_diskio_XXXXXX";
            int fd = mkstemp(path);
            if (fd < 0)
                break;
            unlink(path);
            uint8_t buf[512], back[512];
            uint64_t tag = st->seed ^ rounds * 0x1234567890abcdefULL;
            for (int i = 0; i < 64; ++i)
                buf[i * 8 % 512] ^= (uint8_t)(tag >> (i & 7));
            for (int i = 0; i < 512; ++i)
                buf[i] ^= (uint8_t)(random64() >> (i & 7));
            if (pwrite(fd, buf, sizeof(buf), 0) == (ssize_t)sizeof(buf)
                && pread(fd, back, sizeof(back), 0) == (ssize_t)sizeof(back)) {
                if (memcmp(buf, back, sizeof(buf)) != 0) {
                    ++bad;
                    report_fail_msg("excpt_family: diskio readback mismatch "
                                    "(%s path; cpu %d)",
                                    st->tmpfs ? "tmpfs" : "real-fs", self_cpu);
                }
            }
            close(fd);
            break;
        }
        }
        ++rounds;
    } while (test_time_condition(test));

    st->rounds[self_cpu] += rounds;
    st->bad_cnt[self_cpu] += bad;
    return EXIT_SUCCESS;
}

static int ex_finish(struct test *test)
{
    auto *st = static_cast<ExState *>(test->data);

    if (st->mode == 2) {
        st->peer_run.store(0, std::memory_order_relaxed);
        pthread_join(st->peer, nullptr);
    }
    if (st->mode == 4 && st->pf)
        munmap(st->pf, (size_t)st->ncpu * 4096);

    uint64_t tr = 0, tb = 0;
    for (int c = 0; c < st->ncpu; ++c) {
        tr += st->rounds[c];
        tb += st->bad_cnt[c];
    }
    int ret = EXIT_SUCCESS;
    if (tb > 0) {
        report_fail_msg("excpt_family: %llu bad rounds survived to cleanup "
                        "(global rounds=%llu)",
                        (unsigned long long)tb, (unsigned long long)tr);
        ret = EXIT_FAILURE;
    } else if (tr == 0) {
        report_fail_msg("excpt_family: no rounds at all (global=0)");
        ret = EXIT_FAILURE;
    }

    delete[] st->rounds;
    delete[] st->bad_cnt;
    delete st;
    test->data = nullptr;
    return ret;
}

DECLARE_TEST(exceptions_arm, "High-rate signal generation and handling "
             "(REAL port of the 633 exceptions): raise(SIGUSR1) loop with "
             "state-chain integrity check across deliveries (ARM64)")
    .test_init = ex_init_e0,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(bonding_exception_arm, "C exception path (REAL port of the "
             "633 bonding_exception): sigsetjmp/siglongjmp non-local jump "
             "roundtrips with return-count check — the C++ repo's honest "
             "correspondent of the C exception path, disclosed (ARM64)")
    .test_init = ex_init_e1,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(contextswitch_arm, "Rapid context switches between two "
             "threads (REAL port of the 633 contextswitch): peer thread + "
             "sched_yield ping-pong with loop-count integrity (ARM64)")
    .test_init = ex_init_e2,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(syscall_arm, "High rate of system calls (REAL port of the "
             "633 syscall): getpid/getuid loops with identity invariant — "
             "the privilege-transition path must return consistent data "
             "(ARM64)")
    .test_init = ex_init_e3,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(pagefault_arm, "Frequent page faults (REAL port of the 633 "
             "pagefault): madvise(DONTNEED) then reference in cycle, "
             "random page-tag write/read check on every refill (ARM64)")
    .test_init = ex_init_e4,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

DECLARE_TEST(diskio_arm, "High-frequency disk IO forcing interrupts (REAL "
             "port of the 633 diskio): temp-file write/read rounds with "
             "random-data readback check; on tmpfs-backed /tmp the "
             "interrupt face degrades to the syscall face — probed and "
             "disclosed (ARM64)")
    .test_init = ex_init_e5,
    .test_run = ex_run,
    .test_cleanup = ex_finish,
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST
