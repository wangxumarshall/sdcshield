#!/usr/bin/env python3
"""“制造入口”型用例：调用栈里没有能搬进用户态的指令时，从用户态反复发起同一个操作，
让内核一次又一次走过出错的那条路径。只接入压力模块 P3（黄金值比较移出循环）。"""
from __future__ import annotations

from . import generate, pressure

EVIDENCE = {"procfs_read": "bytes_read", "futex_pingpong": "ctx_switches"}
DESCRIPTION = {
    "procfs_read": "反复读取内核导出的文件，让内核反复走过出错的那条路径",
    "futex_pingpong": "两个线程之间反复等待和唤醒，让内核反复走过调度器里出错的那条路径",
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
    uint32_t futex_word = 0;         // 0 表示轮到工作线程，1 表示轮到助手线程
    bool helper_stop = false;
    std::thread helper;"""

FUTEX_INIT = """\
    state->helper = std::thread([state] {
        for (;;) {
            while (state->futex_word.load(std::memory_order_acquire) == 0) {
                if (state->helper_stop.load(std::memory_order_relaxed))
                    return;
                syscall(SYS_futex, &state->futex_word, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
            }
            state->futex_word.store(0, std::memory_order_release);
            syscall(SYS_futex, &state->futex_word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        }
    });"""

FUTEX_CLEANUP = """\
    if (state->helper.joinable()) {
        state->helper_stop = true;
        syscall(SYS_futex, &state->futex_word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        state->helper.join();
    }"""

FUTEX_BODY = """\
        /* 制造入口：唤醒助手线程并等它唤醒自己，每完成一次来回就是两次线程切换 */
        state->futex_word.store(1, std::memory_order_release);
        syscall(SYS_futex, &state->futex_word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        while (state->futex_word.load(std::memory_order_acquire) == 1)
            syscall(SYS_futex, &state->futex_word, FUTEX_WAIT_PRIVATE, 1, nullptr, nullptr, 0);
        state->ctx_switches += 1;"""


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
                    "#include <thread>")
        members = FUTEX_MEMBERS
        init_extra, cleanup_extra = FUTEX_INIT, FUTEX_CLEANUP
    else:
        return None
    first = analysis.suspects[0] if analysis.suspects else None
    origin = {
        "来源文件": analysis.record.source.name,
        "记录类型": "可幸存记录",
        "CPU": "—" if analysis.record.cpu is None else str(analysis.record.cpu),
        "出错位置": site,
        "嫌疑指令": "—" if first is None else f"{first.addr:#x} {first.instr.mnemonic} {first.instr.operands}".rstrip(),
        "内核版本": analysis.record.kernel_release or "—",
        "压力模块": f"P3 比较间隔 {repr(float(cfg.compare_interval_s))} 秒",
    }
    return generate.TestSpec(
        test_id=generate.test_id_for(f"entry:{kind}:{detail}"),
        title=f"find_error 自动生成：制造入口（{DESCRIPTION[kind]}）",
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
    )
