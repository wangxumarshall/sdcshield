#!/usr/bin/env python3
"""生成 SDCShield 测试用例：把转写得到的指令序列、压力模块和框架骨架拼成一个 C++ 文件。"""
from __future__ import annotations

import dataclasses
import hashlib
import pathlib

from . import lift, pressure

GEN_DIR = pathlib.Path("tests/cpu/find_error")
GEN_SUBDIR_LINE = "subdir('find_error')"
FE_BUF_BYTES = 65536          # 每个输入缓冲区 64 KB，按 64 KB 对齐
FE_MAX_BUFS = 8
FE_COMPARE_BYTES = 4096       # 一次黄金值比较的字节数（注错验证按这个大小识别要翻位的比较）
SMALL_VALUE = "0x7ff8"        # 缓冲区里的值都很小，按它们算出的地址不会越界
INDEX_MASK = "0x3f"           # 作索引用的寄存器取 0 到 63

CHECK_STATEMENT = ("if (memcmp(state->actual, state->expected, state->bytes) != 0)\n"
                   "        memcmp_or_fail(state->actual, state->expected, "
                   "state->bytes / sizeof(uint64_t), \"find_error: data mismatch\");")
INJECT_STATEMENT = "state->actual[0] ^= 1;"


@dataclasses.dataclass
class TestSpec:
    """一个待生成的测试用例。"""

    test_id: str
    title: str
    origin: dict
    body: str                          # TEST_LOOP 循环体里的代码
    check: str = CHECK_STATEMENT       # fe_check 里的一次黄金值比较
    compare_bytes: int = FE_COMPARE_BYTES
    entry_kind: str = "pinned"         # "pinned"（钉住指令）或 "entry"（制造入口）
    expect_instr: str | None = None
    prelude: str = ""                  # TEST_LOOP 之前的语句
    inject: str = INJECT_STATEMENT     # 打开注错开关时，比较之前故意弄错的一个值
    nbufs: int = 0                     # 输入缓冲区的个数
    compare_interval_s: float = 20.0   # P3：黄金值比较的间隔


def test_id_for(key: str) -> str:
    """用例名由规范化后的指令序列决定：序列相同，用例名就相同。"""
    return "find_error_" + hashlib.sha1(key.encode("utf-8")).hexdigest()[:8]


def _sequence_key(items) -> str:
    return ";".join(f"{item.instr.mnemonic} {item.instr.operands}" for item in items)


def _unique(seq):
    seen, ordered = set(), []
    for item in seq:
        if item not in seen:
            seen.add(item)
            ordered.append(item)
    return ordered


def spec_from_lift(analysis, lifted: lift.LiftResult, cfg: pressure.PressureConfig) -> TestSpec:
    """由转写结果生成用例规格：钉住的指令操作 bufs_a，纯 C++ 模型用同样的输入操作 bufs_b。"""
    items = lifted.items
    produced = _unique(reg for item in items for reg in lift.writes(item.instr))
    read = _unique(reg for item in items for reg in item.inputs)
    bases = _unique(mem[0] for item in items for mem in [lift.memory(item.instr)] if mem)
    indexes = {mem[2] for item in items for mem in [lift.memory(item.instr)] if mem}
    inputs = [reg for reg in read if reg not in produced]
    buf_regs = [reg for reg in inputs if reg in bases or reg not in indexes]
    index_regs = [reg for reg in inputs if reg in indexes and reg not in bases]
    if len(buf_regs) > FE_MAX_BUFS:
        raise ValueError(f"输入缓冲区超过 {FE_MAX_BUFS} 个")

    lines = ["        /* 输入：地址寄存器指向测试自己的缓冲区，索引寄存器取小的随机数 */"]
    for number, reg in enumerate(buf_regs):
        lines.append(f"        uint64_t v_{reg} = reinterpret_cast<uint64_t>(state->bufs_a[{number}]);")
        lines.append(f"        uint64_t m_{reg} = reinterpret_cast<uint64_t>(state->bufs_b[{number}]);")
    for reg in index_regs:
        lines.append(f"        uint64_t v_{reg} = random64() & {INDEX_MASK};")
        lines.append(f"        uint64_t m_{reg} = v_{reg};")
    for reg in produced:
        lines.append(f"        uint64_t v_{reg} = 0;")
        lines.append(f"        uint64_t m_{reg} = 0;")
    lines.append("        /* 嫌疑指令序列：指令原样钉住 */")
    lines += [f"        {item.code}" for item in items]
    slot = 0
    slots_of = {}
    for number, item in enumerate(items):
        for reg in lift.writes(item.instr):
            slots_of.setdefault(number, []).append((slot, reg))
            lines.append(f"        state->actual[{slot}] = v_{reg};")
            slot += 1
    lines.append("        /* 黄金值：用纯 C++ 从同样的输入算出同样的结果 */")
    lines += [f"        {lift.model_code(item.instr)}" for item in items]
    for number, item in enumerate(items):
        for slot_number, reg in slots_of.get(number, []):
            lines.append(f"        state->expected[{slot_number}] = m_{reg};")
    modules = []
    # P1：钉住指令的序列都属于访存类，接入连续写入（同一地址、不同地址两种形态）
    lines.append("        /* 压力模块 P1：连续写入 */")
    lines += ["        " + line for line in pressure.p1_code(cfg, True).splitlines()]
    lines += ["        " + line for line in pressure.p1_code(cfg, False).splitlines()]
    modules.append(f"P1 连续写入 {cfg.stores} 次")
    # P2：有“运算指令的结果被后面的指令当作基址使用”的形状时，比对算出的地址
    composed = None
    for number, item in enumerate(items):
        if lift.classify(item.instr) != "alu":
            continue
        dest = lift.writes(item.instr)
        later_bases = [mem[0] for later in items[number + 1:]
                       for mem in [lift.memory(later.instr)] if mem]
        if any(reg in later_bases for reg in dest):
            composed = dest[0]
            break
    if composed:
        lines.append("        /* 压力模块 P2：解引用之前比对算出的地址与预期的地址 */")
        lines.append(f"        uint64_t fe_composed = v_{composed};")
        lines.append(f"        uint64_t fe_expected = m_{composed};")
        lines += ["        " + line for line in pressure.p2_code(cfg).splitlines()]
        modules.append(f"P2 地址比对 {cfg.addr_checks} 次")
    modules.append(f"P3 比较间隔 {repr(float(cfg.compare_interval_s))} 秒")

    site = analysis.victim.frame if analysis.victim else (analysis.record.pc_sym or "—")
    function = site.split("+")[0]
    offset = site.split("+")[1].split("/")[0] if "+" in site else ""
    first = analysis.suspects[0] if analysis.suspects else None
    origin = {
        "来源文件": analysis.record.source.name,
        "记录类型": "致命记录" if analysis.record.kind.name == "OOPS" else analysis.record.kind.name,
        "CPU": "—" if analysis.record.cpu is None else str(analysis.record.cpu),
        "出错位置": site,
        "嫌疑指令": "—" if first is None else f"{first.addr:#x} {first.instr.mnemonic} {first.instr.operands}".rstrip(),
        "内核版本": analysis.record.kernel_release or "—",
        "压力模块": "；".join(modules),
    }
    return TestSpec(
        test_id=test_id_for(_sequence_key(items)),
        title=f"find_error 自动生成：{function}+{offset}" if offset else f"find_error 自动生成：{function}",
        origin=origin,
        body="\n".join(lines),
        compare_bytes=FE_COMPARE_BYTES,
        entry_kind="pinned",
        expect_instr=lifted.expect_instr,
        prelude=pressure.p3_decl(),
        nbufs=len(buf_regs),
        compare_interval_s=cfg.compare_interval_s,
    )


def render(spec: TestSpec) -> str:
    """把用例规格渲染成一个完整的测试源文件。"""
    if not spec.body.strip():
        raise ValueError("负载为空")
    if not spec.check.strip():
        raise ValueError("缺少黄金值比较")
    origin = "\n".join(f"// {key}：{value}" for key, value in spec.origin.items())
    pressure_cfg = pressure.PressureConfig(compare_interval_s=spec.compare_interval_s)
    return TEMPLATE.format(
        test_id=spec.test_id,
        title=spec.title,
        origin=origin,
        nbufs=spec.nbufs,
        prelude=spec.prelude,
        body=spec.body,
        inject=spec.inject,
        check=spec.check,
        tick=pressure.p3_tick(pressure_cfg, "fe_check(test)"),
        final=pressure.p3_final("fe_check(test)"),
        small=SMALL_VALUE,
        buf_bytes=FE_BUF_BYTES,
        max_bufs=FE_MAX_BUFS,
        compare_bytes=spec.compare_bytes,
    )


TEMPLATE = """\
/* SPDX-License-Identifier: Apache-2.0 */
//
// {title}
// 由 scripts/find_error 自动生成，请勿手工修改；重新运行 find_error 会覆盖本文件。
//
// 来源
{origin}
//
// 设计：嫌疑指令序列原样钉住（单条内联汇编，寄存器由编译器分配），在测试自己的缓冲区上
// 反复执行。同一序列另有一份纯 C++ 的计算，从同样的输入算出黄金值；两条路用的缓冲区
// 内容相同但互不触碰，任何一边的结果不同就是检出。
// 压力模块：P1 同一地址连续多次写入；P2 解引用之前多次比对算出的地址；P3 黄金值比较
// 移出循环，按固定时间间隔进行，每段运行结束前再做一次最终比较。
//
// 已知边界：
//  - 这是按 panic 现场形状做的假设性激发设计，没有检出不代表用例无效。
//  - 黄金值比较按间隔进行，发现错误最多延迟一个间隔。
//  - 输入缓冲区里的值都限制在 {small} 以内，这样按这些值算出的地址一定落在缓冲区内；
//    因此被装载的数据取值范围有限。
//  - 质量级别为 BETA，需要 --quality=0 或 --quality=-1 才会运行。

#if !defined(__aarch64__)
/* 只在 aarch64 上有内容 */
#else

#include <sandstone.h>
#include "find_error_inject.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {{

constexpr size_t FE_BUF_BYTES = {buf_bytes};
constexpr size_t FE_MAX_BUFS = {max_bufs};
constexpr size_t FE_BUFS = {nbufs};
constexpr size_t FE_COMPARE_BYTES = {compare_bytes};
constexpr uint64_t FE_SMALL_VALUE = {small};

struct FeState {{
    uint64_t *actual = nullptr;      // 指令序列的结果与压力写入区（真实值）
    uint64_t *expected = nullptr;    // 对应的黄金值
    size_t bytes = FE_COMPARE_BYTES;
    uint64_t *bufs_a[FE_MAX_BUFS] = {{}};   // 钉住的指令使用的缓冲区
    uint64_t *bufs_b[FE_MAX_BUFS] = {{}};   // 纯 C++ 模型使用的缓冲区，内容与 bufs_a 相同
}};

void fe_release(FeState *state)
{{
    free(state->actual);
    free(state->expected);
    for (uint64_t *buffer : state->bufs_a)
        free(buffer);
    for (uint64_t *buffer : state->bufs_b)
        free(buffer);
    state->actual = nullptr;
    state->expected = nullptr;
}}

int fe_init(struct test *test)
{{
    auto *state = new FeState();
    state->actual = static_cast<uint64_t *>(aligned_alloc(64, FE_COMPARE_BYTES));
    state->expected = static_cast<uint64_t *>(aligned_alloc(64, FE_COMPARE_BYTES));
    if (!state->actual || !state->expected) {{
        fe_release(state);
        delete state;
        return -ENOMEM;
    }}
    memset(state->actual, 0, FE_COMPARE_BYTES);
    memset(state->expected, 0, FE_COMPARE_BYTES);
    for (size_t index = 0; index < FE_BUFS; ++index) {{
        state->bufs_a[index] = static_cast<uint64_t *>(aligned_alloc(65536, FE_BUF_BYTES));
        state->bufs_b[index] = static_cast<uint64_t *>(aligned_alloc(65536, FE_BUF_BYTES));
        if (!state->bufs_a[index] || !state->bufs_b[index]) {{
            fe_release(state);
            delete state;
            return -ENOMEM;
        }}
        for (size_t slot = 0; slot < FE_BUF_BYTES / sizeof(uint64_t); ++slot)
            state->bufs_a[index][slot] = random64() & FE_SMALL_VALUE;
        memcpy(state->bufs_b[index], state->bufs_a[index], FE_BUF_BYTES);
    }}
    test->data = state;
    return EXIT_SUCCESS;
}}

void fe_check(struct test *test)
{{
    FeState *state = static_cast<FeState *>(test->data);
#ifdef FIND_ERROR_INJECT
    {inject}
#endif
    {check}
    for (size_t index = 0; index < FE_BUFS; ++index)
        memcmp_or_fail(state->bufs_a[index], state->bufs_b[index], FE_BUF_BYTES / sizeof(uint64_t),
                       "find_error: buffer %zu mismatch", index);
}}

int fe_run(struct test *test, int /*cpu*/)
{{
    FeState *state = static_cast<FeState *>(test->data);
    {prelude}
    TEST_LOOP(test, 1 << 14) {{
{body}
        {tick}
    }}
    {final}
    return EXIT_SUCCESS;
}}

int fe_cleanup(struct test *test)
{{
    FeState *state = static_cast<FeState *>(test->data);
    if (state) {{
        fe_release(state);
        delete state;
        test->data = nullptr;
    }}
    return EXIT_SUCCESS;
}}

}} // namespace

DECLARE_TEST({test_id},
             "{title}: 嫌疑指令序列的钉住版本，带 P1/P2/P3 压力模块（ARM64）")
    .test_init = fe_init,
    .test_run = fe_run,
    .test_cleanup = fe_cleanup,
    .fracture_loop_count = -1,   /* never fracture (arm_add convention) */
    .quality_level = TEST_QUALITY_BETA,
END_DECLARE_TEST

#endif
"""


def render_meson(filenames: list) -> str:
    """生成目录的 meson.build：写法照 tests/cpu/supplement/meson.build。"""
    listed = "".join(f"        '{name}',\n" for name in sorted(filenames))
    library = ""
    if filenames:
        library = """
    if find_error_sources.length() > 0
        find_error_lib = static_library(
            'tests_find_error',
            find_error_sources,
            build_by_default: false,
            include_directories: [
                framework_incdir,
            ],
            dependencies: [
                boost_dep,
            ],
            cpp_args: [
                debug_c_flags,
                default_cpp_warn,
                default_cpp_flags,
                march_generic_flags,
                '-march=armv8.1-a',
            ],
        )

        sandstone_tests += [
            find_error_lib,
        ]
    endif
"""
    return ("""# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# find_error/: 由 scripts/find_error 自动生成的测试用例（2026-12-19 起）。
# 请勿手工修改本文件：重新运行 find_error 会覆盖它。全部 BETA；x86-64 不参与构建。

if host_machine.cpu_family() == 'aarch64'
    find_error_sources = files(
""" + listed + """    )
""" + library + """endif
""")


def render_inject_header(enabled: bool) -> str:
    return "#define FIND_ERROR_INJECT 1\n" if enabled else "/* find_error: 注错开关关闭 */\n"


def _write_if_changed(path: pathlib.Path, content: str) -> None:
    if not path.exists() or path.read_text(encoding="utf-8") != content:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def _ensure_subdir(repo: pathlib.Path) -> None:
    meson = repo / "tests" / "cpu" / "meson.build"
    text = meson.read_text(encoding="utf-8") if meson.exists() else ""
    if GEN_SUBDIR_LINE not in text:
        addition = ("# find_error/: 从 panic 信息自动生成的测试用例（scripts/find_error）。\n"
                    f"{GEN_SUBDIR_LINE}\n")
        text = text + ("\n" if text and not text.endswith("\n\n") else "") + addition
        meson.parent.mkdir(parents=True, exist_ok=True)
        meson.write_text(text, encoding="utf-8")


def write_tests(repo: pathlib.Path, specs) -> list:
    """写出用例源码、目录的 meson.build 和关闭状态的注错开关头文件。
    内容相同的文件不重写。返回每个用例的源码路径。"""
    repo = pathlib.Path(repo)
    by_id = {}
    for spec in specs:
        by_id.setdefault(spec.test_id, spec)
    directory = repo / GEN_DIR
    written = []
    for test_id in sorted(by_id):
        path = directory / f"{test_id}.cpp"
        _write_if_changed(path, render(by_id[test_id]))
        written.append(path)
    existing = sorted(p.name for p in directory.glob("find_error_*.cpp")) if directory.is_dir() else []
    _write_if_changed(directory / "meson.build", render_meson(existing))
    _write_if_changed(directory / "find_error_inject.h", render_inject_header(False))
    _ensure_subdir(repo)
    return written


def write_inject_header(repo: pathlib.Path, enabled: bool) -> None:
    path = pathlib.Path(repo) / GEN_DIR / "find_error_inject.h"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(render_inject_header(enabled), encoding="utf-8")
