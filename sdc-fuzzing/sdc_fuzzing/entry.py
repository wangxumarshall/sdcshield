#!/usr/bin/env python3
"""“制造入口”型用例：调用栈里没有能搬进用户态的指令时，从用户态反复发起同一个操作，
让内核一次又一次走过出错的那条路径。只接入压力模块 P3（黄金值比较移出循环）。"""
from __future__ import annotations

from . import generate, pressure, records

EVIDENCE = {"procfs_read": "bytes_read", "futex_pingpong": "ctx_switches",
            "trampoline_flood": "page_faults"}
DESCRIPTION = {
    "procfs_read": "反复读取内核导出的文件，让内核反复走过出错的那条路径",
    "futex_pingpong": "两个线程之间反复等待和唤醒，让内核反复走过调度器里出错的那条路径",
    "trampoline_flood": "在用户态反复制造缺页，让内核反复走过缺页异常处理路径",
}

READ_BODY = """\
        /* 制造入口：反复读取 {path} */
        {{
            int fe_fd = open("{path}", O_RDONLY | O_CLOEXEC);
            if (fe_fd >= 0) {{
                char fe_buffer[4096];
                ssize_t fe_got;
                while ((fe_got = read(fe_fd, fe_buffer, sizeof(fe_buffer))) > 0)
                    state->bytes_read += (uint64_t)fe_got;
                close(fe_fd);
            }}
        }}"""

FUTEX_MEMBERS = """\
    uint64_t ctx_switches = 0;       // 完成的等待与唤醒来回次数
    std::atomic<uint32_t> futex_word{0};   // 0 表示轮到工作线程，1 表示轮到助手线程
    std::atomic<bool> helper_stop{false};
    std::thread helper;"""

# futex 系统调用要的是 32 位整数的地址；原子变量与它地址相同、大小相同
FUTEX_WORD = "reinterpret_cast<uint32_t *>(&state->futex_word)"

FUTEX_INIT = """\
    state->helper = std::thread([state] {
        // 等待带 100 毫秒的超时：工作线程结束的那一刻，本线程可能刚检查过停止标志、还没进入等待，
        // 清理时发出的唤醒会落空。有了超时，本线程最多再等 100 毫秒就重新检查停止标志
        const timespec fe_wait{0, 100 * 1000 * 1000};
        for (;;) {
            while (state->futex_word.load(std::memory_order_acquire) == 0) {
                if (state->helper_stop.load(std::memory_order_relaxed))
                    return;
                syscall(SYS_futex, """ + FUTEX_WORD + """, FUTEX_WAIT_PRIVATE, 0, &fe_wait, nullptr, 0);
            }
            state->futex_word.store(0, std::memory_order_release);
            syscall(SYS_futex, """ + FUTEX_WORD + """, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        }
    });"""

FUTEX_CLEANUP = """\
    if (state->helper.joinable()) {
        state->helper_stop = true;
        syscall(SYS_futex, """ + FUTEX_WORD + """, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        state->helper.join();
    }"""

FUTEX_BODY = """\
        /* 制造入口：唤醒助手线程并等它唤醒自己，每完成一次来回就是两次线程切换 */
        state->futex_word.store(1, std::memory_order_release);
        syscall(SYS_futex, """ + FUTEX_WORD + """, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        while (state->futex_word.load(std::memory_order_acquire) == 1)
            syscall(SYS_futex, """ + FUTEX_WORD + """, FUTEX_WAIT_PRIVATE, 1, nullptr, nullptr, 0);
        state->ctx_switches += 1;"""


TRAMPOLINE_MEMBERS = """\
    unsigned char *page = nullptr;      // 每轮重新缺页的一页内存
    uint64_t page_faults = 0;           // 本线程运行期间的次要缺页次数"""

TRAMPOLINE_BODY = """\
        /* 制造入口：先把这页丢弃，再读它。每次读取都是一次缺页，内核要走一遍缺页异常处理；
         * 做法沿用 0203 的 trampoline_flood，不去读不可读的页面（那会让进程真的崩溃） */
        if (state->page != nullptr) {
            madvise(state->page, FE_PAGE_BYTES, MADV_DONTNEED);
            volatile unsigned char fe_value = state->page[0];
            (void)fe_value;
            mprotect(state->page, FE_PAGE_BYTES, PROT_NONE);
            mprotect(state->page, FE_PAGE_BYTES, PROT_READ | PROT_WRITE);
        }"""

TRAMPOLINE_INIT = """\
    state->page = static_cast<unsigned char *>(aligned_alloc(65536, FE_PAGE_BYTES));
    if (state->page == nullptr) {
        fe_release(state);
        delete state;
        return -ENOMEM;
    }"""

TRAMPOLINE_FINAL = """\
    {
        rusage usage{};
        if (getrusage(RUSAGE_THREAD, &usage) == 0)
            state->page_faults = static_cast<uint64_t>(usage.ru_minflt);
    }"""

TRAMPOLINE_CLEANUP = """\
    free(state->page);
    state->page = nullptr;"""


def spec_from_trigger(analysis, cfg: pressure.PressureConfig):
    """按调用栈决定的触发方式生成用例规格；没有触发方式时返回 None。"""
    if not analysis.trigger:
        return None
    kind, detail = analysis.trigger
    site = analysis.victim.frame if analysis.victim else "—"
    if kind == "procfs_read":
        body = READ_BODY.format(path=detail)
        includes = "#include <fcntl.h>\n#include <unistd.h>"
        members = "    uint64_t bytes_read = 0;        // 从文件读到的字节数"
        granularity = 1                 # 读一次文件要毫秒级，每轮都检查时间
        init_extra = cleanup_extra = ""
    elif kind == "futex_pingpong":
        body = FUTEX_BODY
        granularity = 1 << 14
        includes = ("#include <atomic>\n#include <linux/futex.h>\n#include <sys/syscall.h>\n"
                    "#include <thread>\n#include <time.h>")
        members = FUTEX_MEMBERS
        init_extra, cleanup_extra = FUTEX_INIT, FUTEX_CLEANUP
    elif kind == "trampoline_flood":
        body = TRAMPOLINE_BODY
        granularity = 1 << 14
        includes = "#include <sys/mman.h>\n#include <sys/resource.h>"
        members = TRAMPOLINE_MEMBERS
        init_extra, cleanup_extra = TRAMPOLINE_INIT, TRAMPOLINE_CLEANUP
    else:
        return None
    first = analysis.suspects[0] if analysis.suspects else None
    origin = {
        "来源文件": records.source_label(analysis.record.source),
        "记录类型": "可幸存记录",
        "CPU": "—" if analysis.record.cpu is None else str(analysis.record.cpu),
        "出错位置": site,
        "嫌疑指令": "—" if first is None else f"{first.addr:#x} {first.instr.mnemonic} {first.instr.operands}".rstrip(),
        "内核版本": analysis.record.kernel_release or "—",
        "压力模块": f"P3 比较间隔 {repr(float(cfg.compare_interval_s))} 秒",
    }
    return generate.TestSpec(
        test_id=generate.test_id_for(f"entry:{kind}:{detail}"),
        title=f"sdc-fuzzing 自动生成：制造入口（{DESCRIPTION[kind]}）",
        origin=origin,
        body=body,
        entry_kind="entry",
        expect_instr=None,
        prelude=pressure.p3_decl(),
        evidence=EVIDENCE[kind],
        includes=includes,
        members=members,
        init_extra=init_extra,
        cleanup_extra=cleanup_extra,
        compare_interval_s=cfg.compare_interval_s,
        loop_granularity=granularity,
        final_extra=TRAMPOLINE_FINAL if kind == "trampoline_flood" else "",
        kind_label=f"制造入口（{DESCRIPTION[kind]}）",
        modules_label="P3",
    )
