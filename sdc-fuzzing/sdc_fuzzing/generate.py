#!/usr/bin/env python3
"""生成 SDCShield 测试用例：把转写得到的指令序列、压力模块和框架骨架拼成一个 C++ 文件。"""
from __future__ import annotations

import dataclasses
import hashlib
import pathlib
import re

from . import lift, pressure, records

GEN_DIR = pathlib.Path("tests/cpu/sdc_fuzzing")
GEN_SUBDIR_LINE = "subdir('sdc_fuzzing')"
FE_BUF_BYTES = 65536          # 每个输入缓冲区 64 KB，按 64 KB 对齐
FE_MAX_BUFS = 8
FE_COMPARE_BYTES = 4096       # 一次黄金值比较的字节数（注错验证按这个大小识别要翻位的比较）
SMALL_VALUE = 0x7ff8          # 缓冲区里的值都很小，按它们算出的地址不会越界（有按比例放大的索引时再减小，见 small_value_for）
INDEX_MASK = "0x3f"           # 作索引用的寄存器取 0 到 63

CHECK_STATEMENT = ("if (memcmp(state->actual, state->expected, state->bytes) != 0)\n"
                   "        memcmp_or_fail(state->actual, state->expected, "
                   "state->bytes / sizeof(uint64_t), \"sdc-fuzzing: data mismatch\");")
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
    small_value: str = hex(SMALL_VALUE)  # 缓冲区里的值的上限（有按比例放大的索引时更小，见 small_value_for）
    entry_kind: str = "pinned"         # "pinned"（钉住指令）或 "entry"（制造入口）
    expect_instr: str | None = None
    prelude: str = ""                  # TEST_LOOP 之前的语句
    inject: str = INJECT_STATEMENT     # 打开注错开关时，比较之前故意弄错的一个值
    nbufs: int = 0                     # 输入缓冲区的个数
    compare_interval_s: float = 20.0   # P3：黄金值比较的间隔
    includes: str = ""                 # 额外的头文件
    members: str = ""                  # FeState 里的额外成员
    init_extra: str = ""               # fe_init 末尾的额外语句
    cleanup_extra: str = ""            # fe_cleanup 开头的额外语句
    evidence: str = ""                 # 运行证据对应的 state 成员名（“制造入口”型用例用）
    loop_granularity: int = 1 << 14    # TEST_LOOP 每多少轮检查一次时间
    pointer_buffers: list = dataclasses.field(default_factory=list)   # 每个输入缓冲区是否填指针
    instr_shapes: list = dataclasses.field(default_factory=list)      # 钉住的指令的形状
    final_extra: str = ""               # fe_run 末尾、最终比较之前的语句
    kind_label: str = "嫌疑指令序列的钉住版本"   # 用例是哪一类，写在用例描述里
    modules_label: str = "P1/P2/P3"     # 实际接入的压力模块，写在用例描述里
    random_buffers: list = dataclasses.field(default_factory=list)   # 每个输入缓冲区是否填完整的 64 位随机数
    extra_check: str = ""               # fe_check 里额外的一次比较（运算轮换的结果）
    widened: bool = False               # 是否把只作为数据读取的装载加宽为一次读 16 个字节


def test_id_for(key: str) -> str:
    """用例名由规范化后的指令序列决定：序列相同，用例名就相同。"""
    return "sdc_fuzzing_" + hashlib.sha1(key.encode("utf-8")).hexdigest()[:8]


def _sequence_key(items) -> str:
    # 只差寄存器编号的序列是同一种序列，共用一个用例
    return ";".join(lift.shape(item.instr) for item in items)


def instruction_shapes(spec: TestSpec) -> list:
    """钉住的每条指令的形状，验证时逐条在反汇编里核对。"""
    return list(spec.instr_shapes)


def _unique(seq):
    seen, ordered = set(), []
    for item in seq:
        if item not in seen:
            seen.add(item)
            ordered.append(item)
    return ordered


def suspect_text(first, items) -> str:
    """文件头里的嫌疑指令。嫌疑指令与出错指令之间隔着跳转或调用时，转写会把它丢弃，
    这时必须写明它没有钉进用例，不能让人以为用例里包含它。"""
    if first is None:
        return "—"
    text = f"{first.addr:#x} {first.instr.mnemonic} {first.instr.operands}".rstrip()
    if any(item.instr.addr == first.addr for item in items):
        return text
    return text + "（与出错指令之间隔着跳转或调用，没有钉进用例；用例只钉住了出错指令所在的代码段）"


def used_later(items, number, reg) -> bool:
    """items[number] 之后是否还有指令读取寄存器 reg。"""
    return any(reg in later.inputs for later in items[number + 1:])


def data_loads_of(items) -> list:
    """只作为数据读取的装载：读回的值不再被后面的指令使用，是这条序列最后读到的数据。
    返回 [(序号, 指令项, 寄存器)]。"""
    return [(number, item, reg) for number, item in enumerate(items)
            if lift.classify(item.instr) == "load" for reg in lift.writes(item.instr)
            if not used_later(items, number, reg)]


def has_widenable_load(lifted: lift.LiftResult) -> bool:
    """这条序列里有没有既只作为数据读取、又可以加宽的装载。有这样的装载时才生成 16 字节读取的版本。"""
    return any(lift.is_plain_load64(item.instr) for _number, item, _reg in data_loads_of(lifted.items))


def small_value_for(items, input_indexes) -> str:
    """缓冲区里的值的上限。序列里算出来的值（例如装载的结果）可能被用作按比例放大的索引（如 [x20, x8, lsl #3]）：
    0x7ff8 左移 3 位就超出了 64 KB 的缓冲区，所以上限要按放大的倍数减小，算出的地址才不会越界。
    索引寄存器直接取输入的小随机数时（input_indexes，另有上限），不影响缓冲区里的值。"""
    shifts = [int(mem[4] or 0) for item in items for mem in [lift.memory(item.instr)]
              if mem and mem[2] is not None and mem[2] not in input_indexes]
    imms = [int(mem[1] or 0) for item in items for mem in [lift.memory(item.instr)] if mem]
    # 地址 = 基址 + 立即数 + (值 << 移位量)。按原来的上限算出的最大地址，加上立即数和一次读取的 16 个字节
    # 超出缓冲区时，上限再相应减小
    shift = max(shifts, default=0)
    room = FE_BUF_BYTES - 16 - max(imms, default=0)
    return hex(min(SMALL_VALUE >> shift, room >> shift))


def spec_from_lift(analysis, lifted: lift.LiftResult, cfg: pressure.PressureConfig,
                   recipe: bool = False, widen: bool = False) -> TestSpec:
    """由转写结果生成用例规格：钉住的指令操作 bufs_a，纯 C++ 模型用同样的输入操作 bufs_b。

    recipe 为 True 时带上已验证有效的用例里起作用的几样做法：只作为数据读取的缓冲区填完整的 64 位随机数，
    循环开头有一条结果不用的读取，读回的数据与另一个随机数做一次运算（运算种类每轮更换），结果连续写两次。
    widen 为 True 时把只作为数据读取的装载改成一次读 16 个字节。
    """
    items = lifted.items
    # 压力模块 P1 从第 P1_BASE 个槽位开始写，并且同时写真实值和黄金值；
    # 指令序列的结果不能落到这个区域里，否则会被 P1 写成两边相同的值，不再受到检查
    # 压力模块 P1 从第 P1_BASE 个槽位写到第 P1_BASE+stores 个槽位，不能超出比较缓冲区
    if pressure.P1_BASE + pressure.p1_slot_count(cfg) > FE_COMPARE_BYTES // 8:
        raise ValueError(f"--stores {cfg.stores} 太大：压力模块 P1 的写入会超出比较缓冲区"
                         f"（{FE_COMPARE_BYTES // 8} 个槽位）")
    result_slots = sum(len(lift.writes(item.instr)) for item in items)
    if result_slots > pressure.P1_BASE:
        raise ValueError(f"指令序列的结果要占 {result_slots} 个槽位，会与压力模块 P1 的写入区"
                         f"（从第 {pressure.P1_BASE} 个槽位开始）重叠")
    produced = _unique(reg for item in items for reg in lift.writes(item.instr))
    bases = _unique(mem[0] for item in items for mem in [lift.memory(item.instr)] if mem)
    indexes = {mem[2] for item in items for mem in [lift.memory(item.instr)] if mem}
    # 输入 = 在序列里先被读到、后才被写入（或从不写入）的寄存器
    inputs, defined = [], set()
    for item in items:
        for reg in item.inputs:
            if reg not in defined and reg not in inputs:
                inputs.append(reg)
        defined.update(lift.writes(item.instr))
    buf_regs = [reg for reg in inputs if reg in bases or reg not in indexes]
    index_regs = [reg for reg in inputs if reg in indexes and reg not in bases]
    if len(buf_regs) > FE_MAX_BUFS:
        raise ValueError(f"输入缓冲区超过 {FE_MAX_BUFS} 个")
    # 每个装载结果的用途决定它所在的缓冲区填什么：后面被当作地址使用的必须是指针，
    # 缓冲区里就填指向缓冲区内部的合法指针；参与地址加法的必须是小的偏移量，就填小数值
    pointer_buffers = {reg: False for reg in buf_regs}
    roles, wanted, seen_defined = {}, {}, set()
    for number, item in enumerate(items):
        memory = lift.memory(item.instr)
        base_is_input = bool(memory) and memory[0] in pointer_buffers and memory[0] not in seen_defined
        seen_defined.update(lift.writes(item.instr))
        if lift.classify(item.instr) != "load":
            continue
        for reg in lift.writes(item.instr):
            role = "offset"                              # 不再被使用时按偏移处理
            for later in items[number + 1:]:
                later_memory = lift.memory(later.instr)
                if later_memory and reg in (later_memory[0], later_memory[2]):
                    role = "pointer" if reg == later_memory[0] else "offset"
                    break
                if lift.classify(later.instr) == "alu" and reg in later.inputs:
                    role = "offset"
                    break
            if roles.setdefault(reg, role) != role:
                raise ValueError(f"寄存器 {reg} 既当指针又当偏移，无法准备输入数据")
            if base_is_input:
                if wanted.setdefault(memory[0], role) != role:
                    raise ValueError(f"缓冲区 {memory[0]} 既当指针又当偏移，无法准备输入数据")
                pointer_buffers[memory[0]] = role == "pointer"

    # 往缓冲区里存入地址（作基址用的寄存器的值，或装载得到的指针），也就是别的缓冲区的地址：
    # 两条路径的缓冲区基址不同，这个缓冲区不能逐字节比较，要按“第几个缓冲区、区内偏移”比较
    for item in items:
        memory = lift.memory(item.instr)
        if memory and memory[0] in pointer_buffers and any(
                reg in buf_regs or roles.get(reg) == "pointer" for reg in lift.stored(item.instr)):
            if wanted.get(memory[0]) == "offset":
                raise ValueError(f"缓冲区 {memory[0]} 既当指针又当偏移，无法准备输入数据")
            pointer_buffers[memory[0]] = True

    data_loads = data_loads_of(items)
    # 地址相关的缓冲区：某次装载读回的值后来被当作地址使用，或者参与了地址的运算时，
    # 供给这次装载地址的输入缓冲区必须填小的数值；其余的输入缓冲区只提供数据，可以填完整的 64 位随机数
    small_buffers, depends = set(), {reg: {reg} for reg in buf_regs}
    for number, item in enumerate(items):
        kind = lift.classify(item.instr)
        if kind == "load":
            memory = lift.memory(item.instr)
            source = set()
            for reg in (memory[0], memory[2]) if memory else ():
                source |= depends.get(reg, set())
            for reg in lift.writes(item.instr):
                depends[reg] = set(source)
            if any(used_later(items, number, reg) for reg in lift.writes(item.instr)):
                small_buffers |= source
        elif kind == "alu":
            source = set()
            for reg in item.inputs:
                source |= depends.get(reg, set())
            for reg in lift.writes(item.instr):
                depends[reg] = set(source)
    random_buffers = [bool(recipe) and not pointer_buffers[reg] and reg not in small_buffers
                      for reg in buf_regs]
    widened = {number for number, item, _reg in data_loads if widen and lift.is_plain_load64(item.instr)}
    code_of, model_of, writes_of = {}, {}, {}
    for number, item in enumerate(items):
        regs = lift.writes(item.instr)
        if number in widened:
            # 一次读 16 个字节：两个 64 位数都保存下来，都参与比较
            reg = regs[0]
            code_of[number] = [
                f"        uint64_t fe_addr{number} = {lift.v_address(item.instr)};",
                f"        uint64x2_t fe_vec{number};",
                f'        asm volatile("ldr %q0, [%1]" : "=w"(fe_vec{number}) : "r"(fe_addr{number}) : "memory");',
                f"        v_{reg} = vgetq_lane_u64(fe_vec{number}, 0);",
                f"        uint64_t v_{reg}_hi = vgetq_lane_u64(fe_vec{number}, 1);",
            ]
            model_of[number] = [
                f"        m_{reg} = *(uint64_t *)(uintptr_t)({lift.c_address(item.instr)});",
                f"        uint64_t m_{reg}_hi = *(uint64_t *)(uintptr_t)(({lift.c_address(item.instr)}) + 8);",
            ]
            writes_of[number] = [reg, reg + "_hi"]
        else:
            code_of[number] = [f"        {item.code}"]
            model_of[number] = [f"        {lift.model_code(item.instr)}"]
            writes_of[number] = list(regs)

    lines = []
    with_recipe = bool(recipe) and bool(data_loads)
    if with_recipe:
        # 循环开头的一条读取：结果不使用
        lines.append("        ++fe_round;")
        lines.append("        uint64_t fe_dead = 0;")
        lines.append('        asm volatile("ldr %0, [%1]" : "=r"(fe_dead) : "r"(state->actual) : "memory");')
        lines.append("        (void)fe_dead;")
    lines.append("        /* 输入：地址寄存器指向测试自己的缓冲区，索引寄存器取小的随机数 */")
    for number, reg in enumerate(buf_regs):
        lines.append(f"        uint64_t v_{reg} = reinterpret_cast<uint64_t>(state->bufs_a[{number}]);")
        lines.append(f"        uint64_t m_{reg} = reinterpret_cast<uint64_t>(state->bufs_b[{number}]);")
    for reg in index_regs:
        # 不带移位的寄存器偏移是按字节计算的：取 8 的倍数，读取时才不会跨在两个数据之间
        plain = any(mem and mem[2] == reg and mem[3] is None
                    for item in items for mem in [lift.memory(item.instr)])
        mask = "0x3f8" if plain else INDEX_MASK
        lines.append(f"        uint64_t v_{reg} = random64() & {mask};")
        lines.append(f"        uint64_t m_{reg} = v_{reg};")
    for reg in produced:
        if reg in buf_regs or reg in index_regs:
            continue                     # 已经作为输入声明过
        lines.append(f"        uint64_t v_{reg} = 0;")
        lines.append(f"        uint64_t m_{reg} = 0;")
    if widened:
        lines.append("        /* 嫌疑指令序列：指令原样钉住；只作为数据读取的装载一次读 16 个字节 */")
    else:
        lines.append("        /* 嫌疑指令序列：指令原样钉住 */")
    for number in range(len(items)):
        lines += code_of[number]
    slot = 0
    slots_of = {}
    for number in range(len(items)):
        for reg in writes_of[number]:
            slots_of.setdefault(number, []).append((slot, reg))
            lines.append(f"        state->actual[{slot}] = fe_normalize(v_{reg}, state->bufs_a);")
            slot += 1
    lines.append("        /* 黄金值：用纯 C++ 从同样的输入算出同样的结果 */")
    for number in range(len(items)):
        lines += model_of[number]
    for number in range(len(items)):
        for slot_number, reg in slots_of.get(number, []):
            lines.append(f"        state->expected[{slot_number}] = fe_normalize(m_{reg}, state->bufs_b);")
    extra_check = ""
    if with_recipe:
        # 运算轮换：读回的数据与另一个随机数做一次运算，运算种类每轮在加、异或、与、或之间更换
        data_reg = data_loads[0][2]
        lines.append("        /* 运算轮换：读回的数据与另一个随机数做一次运算，运算种类每轮更换 */")
        source = next((number for number, flag in enumerate(random_buffers) if flag), None)
        lines.append("        uint64_t v_src2 = 0;")
        if source is not None:
            lines.append('        asm volatile("ldr %0, [%1]" : "=r"(v_src2) : '
                         f'"r"(&state->bufs_a[{source}][fe_round & 0x3ff]) : "memory");')
            lines.append(f"        uint64_t m_src2 = state->bufs_b[{source}][fe_round & 0x3ff];")
        else:
            lines.append("        v_src2 = random64();")
            lines.append("        uint64_t m_src2 = v_src2;")
        lines.append("        uint64_t v_rot = 0;")
        for number, (mnemonic, _operator) in enumerate(ROTATIONS):
            lines.append(f"        if ((fe_round & 3) == {number}) {{")
            lines.append(f'            asm volatile("{mnemonic} %0, %1, %2" : "=r"(v_rot) : '
                         f'"r"(v_{data_reg}), "r"(v_src2));')
            lines.append("        }")
        model = " : ".join(f"((fe_round & 3) == {number}) ? (m_{data_reg} {operator} m_src2)"
                           for number, (_mnemonic, operator) in enumerate(ROTATIONS[:-1]))
        lines.append(f"        uint64_t m_rot = {model} : (m_{data_reg} {ROTATIONS[-1][1]} m_src2);")
        # 连续写两次：结果背靠背写进两个位置，两个位置都参与比较
        lines.append('        asm volatile("str %0, [%1]" : : "r"(v_rot), "r"(&state->stores[0]) : "memory");')
        lines.append('        asm volatile("str %0, [%1]" : : "r"(v_rot), "r"(&state->stores[1]) : "memory");')
        lines.append("        state->stores_expected[0] = m_rot;")
        lines.append("        state->stores_expected[1] = m_rot;")
        extra_check = ('memcmp_or_fail(state->stores, state->stores_expected, 2, '
                       '"sdc-fuzzing: rotated result mismatch");')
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
        lines.append(f"        uint64_t fe_composed = fe_normalize(v_{composed}, state->bufs_a);")
        lines.append(f"        uint64_t fe_expected = fe_normalize(m_{composed}, state->bufs_b);")
        lines += ["        " + line for line in pressure.p2_code(cfg).splitlines()]
        modules.append(f"P2 地址比对 {cfg.addr_checks} 次")
    modules.append(f"P3 比较间隔 {repr(float(cfg.compare_interval_s))} 秒")

    site = analysis.victim.frame if analysis.victim else (analysis.record.pc_sym or "—")
    function = site.split("+")[0]
    offset = site.split("+")[1].split("/")[0] if "+" in site else ""
    first = analysis.suspects[0] if analysis.suspects else None
    origin = {
        "来源文件": records.source_label(analysis.record.source),
        "记录类型": "致命记录" if analysis.record.kind.name == "OOPS" else analysis.record.kind.name,
        "CPU": "—" if analysis.record.cpu is None else str(analysis.record.cpu),
        "出错位置": site,
        "嫌疑指令": suspect_text(first, items),
        "内核版本": analysis.record.kernel_release or "—",
        "压力模块": "；".join(modules),
    }
    return TestSpec(
        test_id=test_id_for(_sequence_key(items) + (";16 字节读取" if widen else "")),
        title=(f"sdc-fuzzing 自动生成：{function}+{offset}" if offset else f"sdc-fuzzing 自动生成：{function}")
              + ("（16 字节读取版本）" if widen else ""),
        origin=origin,
        body="\n".join(lines),
        compare_bytes=FE_COMPARE_BYTES,
        small_value=small_value_for(items, index_regs),
        entry_kind="pinned",
        expect_instr=lifted.expect_instr,
        prelude=pressure.p3_decl() + ("\n    uint64_t fe_round = 0;" if with_recipe else ""),
        nbufs=len(buf_regs),
        compare_interval_s=cfg.compare_interval_s,
        pointer_buffers=[pointer_buffers[reg] for reg in buf_regs],
        # 加宽的装载在用例里换成了 16 字节读取：核对时按换后的形状，不再找原来的 8 字节形状
        instr_shapes=[lift.widened_load_shape() if number in widened else lift.shape(item.instr)
                      for number, item in enumerate(items)],
        modules_label="/".join(name.split()[0] for name in modules),
        # 有确认的嫌疑指令时钉住的是嫌疑指令到出错指令的序列；没有时钉住的是出错指令所在的代码段
        kind_label=("嫌疑指令序列的钉住版本" if analysis.suspects else "出错指令所在代码段的钉住版本")
                     + ("，16 字节读取版本" if widened else ""),
        random_buffers=random_buffers,
        extra_check=extra_check,
        widened=bool(widened),
        includes="#include <arm_neon.h>" if widened else "",
    )


# 运算轮换用到的四种运算：助记符和 C++ 里对应的运算符
ROTATIONS = (("add", "+"), ("eor", "^"), ("and", "&"), ("orr", "|"))

_CONTROL_CHARS = re.compile(r"[\x00-\x1f\x7f-\x9f\u2028\u2029]")


def comment_text(value) -> str:
    """写进行注释的文字：换行、回车和其他控制字符一律换成空格。
    来源信息里有取自日志和文件名的文字，不处理的话，其中的换行会让后面的内容变成真正的代码。"""
    return _CONTROL_CHARS.sub(" ", str(value))


def literal_text(value) -> str:
    """写进字符串字面量的文字：转义反斜杠和双引号，控制字符换成空格。"""
    return _CONTROL_CHARS.sub(" ", str(value)).replace("\\", "\\\\").replace('"', '\\"')


def render(spec: TestSpec) -> str:
    """把用例规格渲染成一个完整的测试源文件。"""
    if not spec.body.strip():
        raise ValueError("负载为空")
    if not spec.check.strip():
        raise ValueError("缺少黄金值比较")
    origin = "\n".join(f"// {key}：{comment_text(value)}" for key, value in spec.origin.items())
    description = literal_text(f"{spec.title}: {spec.kind_label}，带 {spec.modules_label} 压力模块（ARM64）")
    pressure_cfg = pressure.PressureConfig(compare_interval_s=spec.compare_interval_s)

    def render_with(normalize: str) -> str:
        return TEMPLATE.format(
            test_id=spec.test_id,
            title=comment_text(spec.title),
            description=description,
            origin=origin,
            nbufs=spec.nbufs,
            prelude=spec.prelude,
            body=spec.body,
            inject=spec.inject,
            check=spec.check,
            tick=pressure.p3_tick(pressure_cfg, "fe_check(test, state)"),
            final=pressure.p3_final("fe_check(test, state)"),
            small=spec.small_value,
            buf_bytes=FE_BUF_BYTES,
            max_bufs=FE_MAX_BUFS,
            compare_bytes=spec.compare_bytes,
            includes=spec.includes,
            granularity="1 << 14" if spec.loop_granularity == 1 << 14 else str(spec.loop_granularity),
            normalize=normalize,
            pointer_list=", ".join(["true" if flag else "false" for flag in spec.pointer_buffers]
                                   + ["false"] * (FE_MAX_BUFS - len(spec.pointer_buffers))),
            random_list=", ".join(["true" if flag else "false" for flag in spec.random_buffers]
                                  + ["false"] * (FE_MAX_BUFS - len(spec.random_buffers))),
            extra_check=spec.extra_check,
            members=spec.members,
            init_extra=spec.init_extra,
            cleanup_extra=spec.cleanup_extra,
            final_extra=spec.final_extra,
            # 运行证据：验证阶段通过环境变量指定一个文件，用例把这条路径被执行的次数记进去。
            # 框架会把测试进程的标准输出丢弃，所以不能靠打印。
            evidence_print=(EVIDENCE_TEMPLATE.format(name=spec.evidence) if spec.evidence else ""),
            aggregate=(f"    shared->evidence.fetch_add(state->{spec.evidence}, std::memory_order_relaxed);"
                       if spec.evidence else ""),
            )

    # 归一化函数只在用到时生成（负载或指针缓冲区的比较用到它），避免“定义了却没有使用”的警告
    rendered = render_with("")
    if "fe_normalize(" in rendered:
        rendered = render_with(NORMALIZE_BLOCK)
    return rendered


NORMALIZE_BLOCK = '''// 指针类的结果按“第几个缓冲区、区内偏移”归一化：两条路径的缓冲区基址不同，
// 直接比较原值会永远不相等；归一化之后，指向同一位置的结果才相等
uint64_t fe_normalize(uint64_t value, uint64_t *const (&buffers)[FE_MAX_BUFS])
{
    for (size_t index = 0; index < FE_BUFS; ++index) {
        uint64_t base = reinterpret_cast<uint64_t>(buffers[index]);
        if (value - base < FE_BUF_BYTES)
            return (static_cast<uint64_t>(index) << 48) | (value - base);
    }
    return value;
}'''


EVIDENCE_TEMPLATE = """\
    if (const char *fe_evidence_file = getenv("SDC_FUZZING_EVIDENCE_FILE")) {{
        if (FILE *fe_file = fopen(fe_evidence_file, "a")) {{
            fprintf(fe_file, "sdc-fuzzing evidence: {name}=%llu\\n",
                    (unsigned long long)shared->evidence.load());
            fclose(fe_file);
        }}
    }}"""

TEMPLATE = """\
/* SPDX-License-Identifier: Apache-2.0 */
//
// {title}
// 由 sdc-fuzzing 自动生成，请勿手工修改；重新运行 sdc-fuzzing 会覆盖本文件。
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
//  - 用作地址或偏移的值限制在 {small} 以内，这样按这些值算出的地址一定落在缓冲区内。
//    只作为数据读取的缓冲区填的是完整的 64 位随机数。
//  - 质量级别为 BETA，需要 --quality=0 或 --quality=-1 才会运行。

#if !defined(__aarch64__)
/* 只在 aarch64 上有内容 */
#else

#include <sandstone.h>
#include "sdc_fuzzing_inject.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <atomic>
#include <new>
{includes}

namespace {{

constexpr size_t FE_BUF_BYTES = {buf_bytes};
constexpr size_t FE_MAX_BUFS = {max_bufs};
constexpr size_t FE_BUFS = {nbufs};
constexpr size_t FE_COMPARE_BYTES = {compare_bytes};
constexpr uint64_t FE_SMALL_VALUE = {small};
constexpr size_t FE_PAGE_BYTES = 4096;
// 指针缓冲区：每个槽位都存放指向本缓冲区前半段的合法指针。装载后要当指针用的数据从这里来。
constexpr bool FE_POINTER_BUFFERS[FE_MAX_BUFS] = {{{pointer_list}}};
// 随机数据缓冲区：只提供数据、不参与地址计算的缓冲区，填完整的 64 位随机数（不均匀的数据才容易检出）
constexpr bool FE_RANDOM_BUFFERS[FE_MAX_BUFS] = {{{random_list}}};

// 框架在每个子进程里只调用一次初始化函数，然后让这个子进程的多个工作线程共用同一个 test->data。
// 所以缓冲区必须每个线程自己一份，跨线程只汇总一个计数。
struct FeShared {{                      // 整个子进程共用：只放跨线程汇总的计数
    std::atomic<uint64_t> evidence{{0}};
}};

struct FeThread {{                     // 每个工作线程自己一份
    uint64_t *actual = nullptr;      // 指令序列的结果与压力写入区（真实值）
    uint64_t *expected = nullptr;    // 对应的黄金值
    size_t bytes = FE_COMPARE_BYTES;
    uint64_t *bufs_a[FE_MAX_BUFS] = {{}};   // 钉住的指令使用的缓冲区
    uint64_t *bufs_b[FE_MAX_BUFS] = {{}};   // 纯 C++ 模型使用的缓冲区，内容与 bufs_a 相同
    uint64_t stores[2] = {{0, 0}};            // 运算轮换的结果连续写入的两个位置（真实值）
    uint64_t stores_expected[2] = {{0, 0}};   // 对应的黄金值
{members}
}};

{normalize}

void fe_release(FeThread *state)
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

FeThread *fe_thread_new()
{{
    auto *state = new (std::nothrow) FeThread();
    if (!state)
        return nullptr;
    auto fail = [state]() {{
        fe_release(state);
        delete state;
        return nullptr;
    }};
    state->actual = static_cast<uint64_t *>(aligned_alloc(64, FE_COMPARE_BYTES));
    state->expected = static_cast<uint64_t *>(aligned_alloc(64, FE_COMPARE_BYTES));
    if (!state->actual || !state->expected)
        return fail();
    // 两个数组初始内容相同（随机数据）；没有被写入的位置始终保持相同
    for (size_t slot = 0; slot < FE_COMPARE_BYTES / sizeof(uint64_t); ++slot)
        state->actual[slot] = random64();
    memcpy(state->expected, state->actual, FE_COMPARE_BYTES);
    for (size_t index = 0; index < FE_BUFS; ++index) {{
        state->bufs_a[index] = static_cast<uint64_t *>(aligned_alloc(65536, FE_BUF_BYTES));
        state->bufs_b[index] = static_cast<uint64_t *>(aligned_alloc(65536, FE_BUF_BYTES));
        if (!state->bufs_a[index] || !state->bufs_b[index])
            return fail();
        if (FE_RANDOM_BUFFERS[index]) {{
            for (size_t slot = 0; slot < FE_BUF_BYTES / sizeof(uint64_t); ++slot)
                state->bufs_a[index][slot] = random64();
            memcpy(state->bufs_b[index], state->bufs_a[index], FE_BUF_BYTES);
        }} else if (FE_POINTER_BUFFERS[index]) {{
            // 两个缓冲区里对应的槽位指向各自缓冲区里的同一位置
            for (size_t slot = 0; slot < FE_BUF_BYTES / sizeof(uint64_t); ++slot) {{
                uint64_t target = (random64() % (FE_BUF_BYTES / 2 / sizeof(uint64_t))) * sizeof(uint64_t);
                state->bufs_a[index][slot] = reinterpret_cast<uint64_t>(state->bufs_a[index]) + target;
                state->bufs_b[index][slot] = reinterpret_cast<uint64_t>(state->bufs_b[index]) + target;
            }}
        }} else {{
            for (size_t slot = 0; slot < FE_BUF_BYTES / sizeof(uint64_t); ++slot)
                state->bufs_a[index][slot] = random64() & FE_SMALL_VALUE;
            memcpy(state->bufs_b[index], state->bufs_a[index], FE_BUF_BYTES);
        }}
    }}
    return state;
}}

int fe_init(struct test *test)
{{
    auto *shared = new (std::nothrow) FeShared();
    if (!shared)
        return -ENOMEM;
    test->data = shared;
    return EXIT_SUCCESS;
}}

void fe_check(struct test *test, FeThread *state)
{{
#ifdef SDC_FUZZING_INJECT
    {inject}
#endif
    {check}
{extra_check}
    for (size_t index = 0; index < FE_BUFS; ++index) {{
        if (FE_POINTER_BUFFERS[index]) {{
            // 指针缓冲区里存放的是各自的地址，不能逐字节比较；按“第几个缓冲区、区内偏移”比较。
            // 存进去的地址可能指向别的缓冲区，所以要在全部缓冲区里归一化
            for (size_t slot = 0; slot < FE_BUF_BYTES / sizeof(uint64_t); ++slot)
                if (fe_normalize(state->bufs_a[index][slot], state->bufs_a)
                    != fe_normalize(state->bufs_b[index][slot], state->bufs_b))
                    memcmp_or_fail(state->bufs_a[index] + slot, state->bufs_b[index] + slot, 1,
                                   "sdc-fuzzing: pointer buffer %zu mismatch at slot %zu", index, slot);
        }} else {{
            memcmp_or_fail(state->bufs_a[index], state->bufs_b[index], FE_BUF_BYTES / sizeof(uint64_t),
                           "sdc-fuzzing: buffer %zu mismatch", index);
        }}
    }}
}}

int fe_run(struct test *test, int /*cpu*/)
{{
    FeShared *shared = static_cast<FeShared *>(test->data);
    (void)shared;                     // 没有运行证据的用例不汇总计数
    FeThread *state = fe_thread_new();
    if (!state)
        return -ENOMEM;
{init_extra}
    {prelude}
    TEST_LOOP(test, {granularity}) {{
{body}
        {tick}
    }}
    {final}
{final_extra}
{cleanup_extra}
{aggregate}
{evidence_print}
    fe_release(state);
    delete state;
    return EXIT_SUCCESS;
}}

int fe_cleanup(struct test *test)
{{
    delete static_cast<FeShared *>(test->data);
    test->data = nullptr;
    return EXIT_SUCCESS;
}}

}} // namespace

DECLARE_TEST({test_id},
             "{description}")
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
    if sdc_fuzzing_sources.length() > 0
        sdc_fuzzing_lib = static_library(
            'tests_sdc_fuzzing',
            sdc_fuzzing_sources,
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
            sdc_fuzzing_lib,
        ]
    endif
"""
    return ("""# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# sdc_fuzzing/: 由 sdc-fuzzing 自动生成的测试用例（2026-12-19 起）。
# 请勿手工修改本文件：重新运行 sdc-fuzzing 会覆盖它。全部 BETA；x86-64 不参与构建。

if host_machine.cpu_family() == 'aarch64'
    sdc_fuzzing_sources = files(
""" + listed + """    )
""" + library + """endif
""")


def render_inject_header(enabled: bool) -> str:
    return "#define SDC_FUZZING_INJECT 1\n" if enabled else "/* sdc-fuzzing: 注错开关关闭 */\n"


def _write_if_changed(path: pathlib.Path, content: str) -> None:
    if not path.exists() or path.read_text(encoding="utf-8") != content:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def _ensure_subdir(repo: pathlib.Path) -> None:
    meson = repo / "tests" / "cpu" / "meson.build"
    text = meson.read_text(encoding="utf-8") if meson.exists() else ""
    if GEN_SUBDIR_LINE not in text:
        addition = ("# sdc_fuzzing/: 从 panic 信息自动生成的测试用例（sdc-fuzzing）。\n"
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
    existing = sorted(p.name for p in directory.glob("sdc_fuzzing_*.cpp")) if directory.is_dir() else []
    _write_if_changed(directory / "meson.build", render_meson(existing))
    _write_if_changed(directory / "sdc_fuzzing_inject.h", render_inject_header(False))
    _ensure_subdir(repo)
    return written


GENERATED_MARK = "由 sdc-fuzzing 自动生成"


def remove_stale(repo: pathlib.Path, keep_ids) -> list:
    """删除以前生成、这次不再保留的用例源码（文件头带有自动生成标记的才算），
    然后按磁盘上剩下的文件重写构建脚本。手写的文件不动。返回删掉的文件。"""
    directory = pathlib.Path(repo) / GEN_DIR
    removed = []
    if directory.is_dir():
        for path in sorted(directory.glob("sdc_fuzzing_*.cpp")):
            if path.stem in set(keep_ids):
                continue
            try:
                marked = GENERATED_MARK in path.read_text(encoding="utf-8", errors="replace")[:600]
            except OSError:
                marked = False
            if marked:
                path.unlink()
                removed.append(path)
    if removed:
        remaining = sorted(p.name for p in directory.glob("sdc_fuzzing_*.cpp"))
        _write_if_changed(directory / "meson.build", render_meson(remaining))
    return removed


def write_inject_header(repo: pathlib.Path, enabled: bool) -> None:
    path = pathlib.Path(repo) / GEN_DIR / "sdc_fuzzing_inject.h"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(render_inject_header(enabled), encoding="utf-8")
