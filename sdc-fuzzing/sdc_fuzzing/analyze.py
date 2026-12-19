#!/usr/bin/env python3
"""分析一条记录：出错指令、坏值形态、寄存器核验、嫌疑指令。"""
from __future__ import annotations

import dataclasses
import re

from . import kernel, lift, records

COPY_FUNCS = ("__memcpy", "memcpy", "copy_to_user", "copy_from_user",
              "__arch_copy_to_user", "__arch_copy_from_user", "strncpy_from_user", "clear_user")
MASK48 = (1 << 48) - 1
LOADS = ("ldr", "ldur", "ldp")
_MEM_RE = re.compile(r"\[([a-z0-9]+)(?:, #(-?\d+))?(?:, ([a-z0-9]+)(?:, [a-z]+ #\d+)?)?\]")
_SYSCALL_RE = re.compile(r"__arm64_sys_(\w+)")
NO_BAD_VALUE = "无坏值（翻译侧故障）"


@dataclasses.dataclass
class Victim:
    """出错（受害）指令。how 为 "pc"（取自 pc）或 "trace"（取自调用栈）。"""

    addr: int
    symbol: str
    frame: str
    how: str


@dataclasses.dataclass
class Suspect:
    """一条嫌疑指令：它产生的值参与了出错地址的计算。rank 为 1 的最可疑。"""

    addr: int
    instr: "kernel.Instr"
    bad_reg: str
    bad_value: int
    writer_kind: str
    reason: str
    rank: int


@dataclasses.dataclass
class Analysis:
    record: records.Record
    victim: Victim | None = None
    far_form: str = "未知"
    wnr: bool | None = None
    address_reg: str | None = None
    suspects: list = dataclasses.field(default_factory=list)
    family: str = ""
    source_type: str = "未知"
    window: list = dataclasses.field(default_factory=list)
    syscall: str | None = None
    trigger: tuple | None = None
    register_math: list = dataclasses.field(default_factory=list)   # 寄存器之间的算术关系
    notes: list = dataclasses.field(default_factory=list)


def far_form(far, esr=None) -> str:
    """出错地址的形态。"""
    if far is None:
        return "未知"
    if far < 0x10000:
        return "空指针加小偏移"
    if (far >> 48) not in (0, 0xFFFF):
        return "高位非零的非规范地址"
    return "垃圾偏移"


def derive_esr_far(rec: records.Record):
    """可幸存记录没有打印出错地址：用 x19（异常状态寄存器）、x21（出错地址）、
    x22（异常类别）反推，三者必须互相吻合。"""
    regs = rec.regs
    if not all(name in regs for name in ("x19", "x21", "x22")):
        return None, None
    esr, far, ec = regs["x19"], regs["x21"], regs["x22"]
    if ec != (esr >> 26) or ec != 0x25:
        return None, None
    return esr, far


def trace_site(rec: records.Record):
    """调用栈里 el1h_64_sync 之后的第一帧，即出错位置；用户态异常时返回 None。"""
    for index, frame in enumerate(rec.trace):
        # 必须整名相等：异常入口前面还有一帧 el1h_64_sync_handler，名字同样以 el1h_64_sync 开头
        if frame.split("+")[0] == "el1h_64_sync":
            following = rec.trace[index + 1] if index + 1 < len(rec.trace) else None
            if following is None or following.split("+")[0].startswith("el0"):
                return None
            return following
    return None


def victim_site(rec: records.Record, kern: "kernel.KernelImage | None"):
    if kern is None:
        return None
    if rec.kind == records.RecKind.OOPS:
        frame = rec.pc_sym
    elif rec.kind == records.RecKind.SURVIVABLE:
        frame = trace_site(rec)
    else:
        return None
    if not frame:
        return None
    try:
        addr = kern.resolve(frame)
    except KeyError:
        return None
    return Victim(addr, frame.split("+")[0], frame,
                  "pc" if rec.kind == records.RecKind.OOPS else "trace")


def register_math(rec: records.Record, limit: int = 12) -> list:
    """不依赖 vmlinux 的寄存器数学自洽核验：对保留下来的寄存器（x19 到 x28、sp）逐个检查。
    找出的关系写成一句话，例如“出错地址 = x27 + 0x120”“x27 = x1 + x20”。"""
    regs = {name: value for name, value in rec.regs.items()
            if name in tuple(f"x{number}" for number in range(19, 29))}
    if rec.sp is not None:
        regs["sp"] = rec.sp
    found = []
    far = rec.far
    if far is not None:
        for name, value in sorted(regs.items()):
            if (value & MASK48) == (far & MASK48):
                found.append(f"出错地址 = {name}")
            else:
                difference = (far & MASK48) - (value & MASK48)
                if 0 < difference <= 0x1000 and difference % 8 == 0:
                    found.append(f"出错地址 = {name} + {difference:#x}")
        for name, value in sorted(regs.items()):
            for other, other_value in sorted(regs.items()):
                if other > name and value == other_value:
                    found.append(f"{name} = {other}")
    for name, value in sorted(regs.items()):
        for left, left_value in sorted(regs.items()):
            for right, right_value in sorted(regs.items()):
                # “a = a + b”这类恒成立的关系没有信息量，不报告
                if left < right and name not in (left, right) \
                        and (left_value + right_value) & MASK48 == value & MASK48:
                    found.append(f"{name} = {left} + {right}")
    # 一个寄存器等于另一个寄存器加一个不太大的偏移：指针与其所在结构体的另一个字段
    for name, value in sorted(regs.items()):
        for other, other_value in sorted(regs.items()):
            difference = (value & MASK48) - (other_value & MASK48)
            if other < name and 0 < difference <= 0x10000 and difference % 8 == 0:
                found.append(f"{name} = {other} + {difference:#x}")
    seen, ordered = set(), []
    for item in found:
        if item not in seen:
            seen.add(item)
            ordered.append(item)
        if len(ordered) >= limit:
            break
    return ordered


def trace_syscall(rec: records.Record):
    match = _SYSCALL_RE.search(" ".join(rec.trace))
    return match.group(1) if match else None


def entry_trigger(rec: records.Record):
    """按调用栈决定“制造入口”型用例从用户态反复发起什么操作。"""
    text = " ".join(rec.trace)
    if "show_interrupts" in text:
        return "procfs_read", "/proc/interrupts"
    if "__arm64_sys_read" in text:
        return "procfs_read", "/proc/stat"
    if "__arm64_sys_futex" in text:
        return "futex_pingpong", ""
    # 调用栈里没有可以重放的系统调用：退回到 0203 的做法，制造用户态缺页让内核走进异常处理路径
    return "trampoline_flood", ""


def _norm(reg: str):
    """把寄存器名统一成 64 位寄存器名；不是通用寄存器时返回 None。"""
    if reg in ("sp", "wsp"):
        return "sp"
    if reg.startswith("w") and reg[1:].isdigit():
        return "x" + reg[1:]
    if reg.startswith("x") and reg[1:].isdigit():
        return reg
    return None


def mem_operand(instr: "kernel.Instr"):
    """取内存操作数：返回 (基址寄存器, 立即数, 索引寄存器或 None)；没有内存操作数返回 None。"""
    match = _MEM_RE.search(instr.operands)
    if not match:
        return None
    base = _norm(match.group(1))
    imm = int(match.group(2)) if match.group(2) else 0
    index = _norm(match.group(3)) if match.group(3) else None
    return base, imm, index


def dest_regs(instr: "kernel.Instr") -> list:
    """这条指令写入的 64 位通用寄存器。"""
    mnemonic = instr.mnemonic
    if mnemonic.startswith(LOADS):
        before = instr.operands.split("[", 1)[0]
        return [reg for reg in (_norm(part.strip()) for part in before.split(",")) if reg]
    if mnemonic.startswith(("str", "stur", "stp", "st", "b", "bl", "br", "cb", "tb", "ret",
                            "cmp", "tst", "ccmp", "ctst")):
        return []
    operands = [part.strip() for part in instr.operands.split(",")] if instr.operands else []
    first = _norm(operands[0]) if operands else None
    return [first] if first else []


def reg_value(rec: records.Record, reg: str):
    if reg == "sp":
        return rec.sp
    return rec.regs.get(reg)


CALLEE_SAVED = {f"x{number}" for number in range(19, 29)}      # x19 到 x28：调用前后保持不变


def _barrier(instr: "kernel.Instr"):
    """这条指令是否切断“前面写入的寄存器值流到后面”。返回 "jump"（无条件跳转或返回）、
    "call"（调用）或 None。条件分支在不跳转时顺序执行，寄存器的值照常流到下一条指令。"""
    mnemonic = instr.mnemonic
    if mnemonic in ("bl", "blr"):
        return "call"
    if mnemonic in ("b", "br", "ret"):
        return "jump"
    return None


def _search_back(window, reg, before_index):
    """在 window[0:before_index] 里从后往前找最后一次写入 reg 的指令，只顺着顺序执行的路径找：
    无条件跳转和返回之后的是另一段代码；调用会改写调用者保存的寄存器（x0 到 x18）。
    返回 (下标, 指令, 阻断处的指令或 None)，前两项在没有写入指令时为 None。"""
    for index in range(before_index - 1, -1, -1):
        instr = window[index]
        if reg in dest_regs(instr):
            return index, instr, None
        barrier = _barrier(instr)
        if barrier == "jump" or (barrier == "call" and reg not in CALLEE_SAVED):
            return None, None, instr
    return None, None, None


def _last_writer(window, reg, before_index):
    """在 window[0:before_index] 里从后往前找最后一次写入 reg 的指令，返回 (下标, 指令)。
    找不到，或者写入指令与后面隔着跳转、返回、调用时，返回 None。"""
    index, instr, _ = _search_back(window, reg, before_index)
    return (index, instr) if instr is not None else None


def _anomalous(value: int) -> bool:
    top = value >> 48
    return value == 0 or top not in (0, 0xFFFF)


def _add_suspect(analysis, rec, instr, reg):
    value = reg_value(rec, reg)
    if value is None:
        analysis.notes.append(f"现场里没有寄存器 {reg} 的值，无法判断 {instr.raw} 带回的值")
        return
    rank = 1 if _anomalous(value) else 2
    analysis.suspects.append(Suspect(
        addr=instr.addr, instr=instr, bad_reg=reg, bad_value=value, writer_kind="load",
        reason=f"{reg} 由装载指令 {instr.mnemonic} {instr.operands} 产生，值为 {value:#x}"
               + ("（为 0 或高位异常）" if rank == 1 else ""),
        rank=rank))


SOURCE_LOAD = "装载返回通路"
SOURCE_ALU = "运算出错"
SOURCE_BAD_REG = "地址寄存器自身就是坏值"
SOURCE_STORE = "写入污染或更早的损坏（需要 vmcore 才能继续追查）"


def _collect_suspects(analysis, rec, victim_index, address_reg):
    found = _last_writer(analysis.window, address_reg, victim_index)
    if not found:
        _, _, barrier = _search_back(analysis.window, address_reg, victim_index)
        if barrier is None:
            analysis.notes.append(f"窗口里找不到写入 {address_reg} 的指令")
        elif _barrier(barrier) == "call":
            analysis.notes.append(f"出错指令之前隔着调用 {barrier.mnemonic} {barrier.operands}；{address_reg} 是"
                                  f"调用者保存的寄存器，调用之后的值不由调用之前的指令决定，无法回溯")
        else:
            analysis.notes.append(f"出错指令之前隔着 {barrier.mnemonic} {barrier.operands}，它前面的代码不在"
                                  f"出错指令的执行路径上，无法确定 {address_reg} 的值由哪条指令写入")
        return
    writer_index, writer = found
    if writer.mnemonic.startswith(LOADS):
        _add_suspect(analysis, rec, writer, address_reg)
    elif writer.mnemonic in ("add", "sub"):
        operands = [part.strip() for part in writer.operands.split(",")]
        for operand in operands[1:3]:
            reg = _norm(operand)
            if reg is None:
                continue
            source = _last_writer(analysis.window, reg, writer_index)
            if source and source[1].mnemonic.startswith(LOADS):
                _add_suspect(analysis, rec, source[1], reg)
            else:
                analysis.notes.append(f"{reg} 的写入指令不在窗口内，或不是装载指令")
    else:
        analysis.notes.append(f"写入 {address_reg} 的是 {writer.mnemonic}，未能回溯到装载指令")
    analysis.suspects.sort(key=lambda item: (item.rank, item.addr))
    # 两个来源装回来的值都不异常，地址却算错了：问题出在地址运算本身
    if analysis.suspects and all(item.rank != 1 for item in analysis.suspects) \
            and _last_writer(analysis.window, address_reg, victim_index) \
            and _last_writer(analysis.window, address_reg, victim_index)[1].mnemonic in ("add", "sub"):
        analysis.source_type_override = SOURCE_ALU


def _classify_family(analysis):
    name = analysis.victim.symbol if analysis.victim else ""
    if name in COPY_FUNCS:
        analysis.family = "内核拷贝函数里的访存"
    elif analysis.suspects or analysis.source_type in (SOURCE_ALU, SOURCE_BAD_REG):
        analysis.family = "地址运算后接索引装载"
    else:
        analysis.family = "数据结构的值损坏"
    analysis.source_type = "装载返回通路" if analysis.suspects else "未知"
    if getattr(analysis, "source_type_override", None):
        analysis.source_type = analysis.source_type_override


def _analyze_survivable(rec, kern, analysis, before, after):
    esr, _far = derive_esr_far(rec)
    if esr is None:
        analysis.notes.append("寄存器 x19、x21、x22 三方核对不吻合，取不到出错地址和异常状态寄存器")
    else:
        analysis.wnr = bool((esr >> 6) & 1)
    analysis.far_form = NO_BAD_VALUE
    analysis.source_type = "翻译侧"
    analysis.register_math = register_math(rec)
    analysis.syscall = trace_syscall(rec)
    analysis.trigger = entry_trigger(rec)
    frame = trace_site(rec)
    name = frame.split("+")[0] if frame else ""
    analysis.family = "内核拷贝函数里的访存" if name in COPY_FUNCS else "其他"
    analysis.victim = victim_site(rec, kern)
    if kern is None:
        analysis.notes.append("没有 vmlinux：只能从调用栈确定出错位置，不能反汇编")
    elif analysis.victim is None:
        analysis.notes.append(f"无法定位出错指令：{frame or '调用栈里没有异常入口帧'} 不在 vmlinux 里")
    if analysis.victim is not None and kern is not None:
        try:
            start, _end = kern.function_range(analysis.victim.addr)
            analysis.window = kern.disassemble(max(start, analysis.victim.addr - 4 * before),
                                               analysis.victim.addr + 4 * (after + 1))
        except KeyError:
            analysis.notes.append(f"无法定位出错指令：地址 {analysis.victim.addr:#x} 不在任何函数内")
    return analysis


def _extended_index(value: int, extend, amount: int) -> int:
    """按地址操作数的要求处理变址寄存器：先按宽度取值并做扩展，再左移放大的位数。
    sxtw、uxtw 只取低 32 位（sxtw 再按有符号数扩展到 64 位），sxtx 按 64 位有符号数看待，lsl 直接左移。"""
    if extend in ("sxtw", "sxtx"):
        bits = 32 if extend == "sxtw" else 64
        value &= (1 << bits) - 1
        if value & (1 << (bits - 1)):
            value -= 1 << bits
    elif extend == "uxtw":
        value &= 0xFFFFFFFF
    return value << amount


def trace_fault_address(analysis, rec, victim_index):
    """出错地址与出错指令的地址操作数核对，并由此回溯嫌疑指令。"""
    memory = mem_operand(analysis.window[victim_index])
    if memory is None:
        analysis.notes.append(f"出错指令 {analysis.window[victim_index].mnemonic} "
                              f"{analysis.window[victim_index].operands} 没有内存操作数")
    else:
        base, imm, index_reg = memory
        analysis.address_reg = base
        base_value = reg_value(rec, base)
        # 地址 = 基址 + 变址寄存器（按指令要求做符号扩展或移位）+ 立即数
        index_value, index_text = 0, ""
        if index_reg is not None:
            index_value = reg_value(rec, index_reg)
            if index_value is not None:
                extend, amount = lift.memory(analysis.window[victim_index])[3:]
                index_value = _extended_index(index_value, extend, int(amount or 0))
                index_text = f"+{index_reg}"
            else:
                index_text = None
        if base_value is None:
            analysis.notes.append(f"现场里没有寄存器 {base} 的值")
        elif index_reg is not None and index_text is None:
            analysis.notes.append(f"现场里没有变址寄存器 {index_reg} 的值，无法核对出错地址")
        elif rec.far is not None and ((base_value + index_value + imm) & MASK48) == (rec.far & MASK48):
            imm_text = f"+{imm}" if imm else ""
            analysis.notes.append(f"出错地址与 {base}{index_text}{imm_text} 吻合")
            _collect_suspects(analysis, rec, victim_index, base)
        elif rec.far is None:
            analysis.notes.append("记录里没有出错地址，无法做地址核对")
        else:
            imm_text = f"+{imm}" if imm else ""
            analysis.notes.append(f"出错地址与出错指令的地址操作数（{base}{index_text}{imm_text}）不吻合")
            # 出错地址是否等于另一个保留下来的寄存器（或它加一个小偏移）
            holder = next((name for name, value in sorted(rec.regs.items())
                           if name.startswith("x") and (value & MASK48) == (rec.far & MASK48)), None)
            if holder is not None:
                analysis.address_reg = holder
                analysis.source_type_override = SOURCE_BAD_REG
                analysis.notes.append(f"出错地址等于寄存器 {holder} 的值，但它不是出错指令的基址")
            else:
                analysis.source_type_override = SOURCE_STORE
                analysis.notes.append("没有任何寄存器的值等于出错地址：坏值可能来自更早的一次写入")


def analyze_record(rec: records.Record, kern: "kernel.KernelImage | None",
                   before: int = 8, after: int = 4) -> Analysis:
    """分析一条记录。kern 为 None 时只做不依赖 vmlinux 的部分。"""
    analysis = Analysis(record=rec)
    if rec.kind == records.RecKind.SURVIVABLE:
        return _analyze_survivable(rec, kern, analysis, before, after)
    if rec.kind != records.RecKind.OOPS:
        analysis.notes.append("这类记录不做分析")
        return analysis
    analysis.wnr = rec.wnr
    analysis.far_form = far_form(rec.far, rec.esr)
    analysis.register_math = register_math(rec)
    if kern is None:
        analysis.notes.append("没有 vmlinux，无法定位出错指令；寄存器数学核验见 register_math")
        return analysis
    analysis.victim = victim_site(rec, kern)
    if analysis.victim is None:
        analysis.notes.append(f"无法定位出错指令：{rec.pc_sym} 不在 vmlinux 里")
        return analysis
    try:
        start, end = kern.function_range(analysis.victim.addr)
    except KeyError:
        analysis.notes.append(f"无法定位出错指令：地址 {analysis.victim.addr:#x} 不在任何函数内")
        return analysis
    analysis.window = kern.disassemble(max(start, analysis.victim.addr - 0x100),
                                       min(end, analysis.victim.addr + 0x40))
    index = next((i for i, instr in enumerate(analysis.window)
                  if instr.addr == analysis.victim.addr), None)
    if index is None:
        analysis.notes.append("反汇编窗口里没有出错指令")
        _classify_family(analysis)
        return analysis
    trace_fault_address(analysis, rec, index)
    _classify_family(analysis)
    return analysis
