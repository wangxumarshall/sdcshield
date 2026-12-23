#!/usr/bin/env python3
"""把嫌疑指令序列转写成用户态可反复执行的 C++ 负载。

做法沿用 0203 测试族：保留访问形状，指令用单条内联汇编钉住，
寄存器由编译器分配（汇编文本里只有 %0、%1 这类占位符，不出现寄存器编号）。
"""
from __future__ import annotations

import dataclasses
import re

from . import kernel

LOADS = ("ldr", "ldur", "ldp")
STORES = ("str", "stur", "stp", "st")
BRANCHES = ("b", "bl", "blr", "br", "cbz", "cbnz", "tbz", "tbnz", "ret")
KERNEL_ONLY = ("mrs", "msr", "dc", "ic", "tlbi", "at", "eret")
ALU3 = ("add", "sub", "orr", "and", "eor", "lsl", "lsr")
COMPARE_BYTES = 4096

_MEM_RE = re.compile(r"\[(\w+)(?:, #(-?\d+))?(?:, (\w+)(?:, (lsl|lsr|sxtw|uxtw|sxtx) #(\d+))?)?\]")
_VECTOR_RE = re.compile(r"^[qds]\d+$")
_WRITEBACK_RE = re.compile(r"\]!|\], #")


@dataclasses.dataclass
class LiftItem:
    """一条转写后的指令。role 取 "pinned"（内联汇编钉住）或 "cpp"（C++ 表达式）。"""

    instr: kernel.Instr
    role: str
    code: str
    inputs: list


@dataclasses.dataclass
class LiftResult:
    """转写结果。status 取 "ok"、"truncated"（范围前面有指令被丢弃）或 "skip"。"""

    status: str
    reason: str
    items: list = dataclasses.field(default_factory=list)
    compare_bytes: int = COMPARE_BYTES
    expect_instr: str | None = None


def classify(instr: kernel.Instr) -> str:
    """指令类别：load、store、alu、mrs_tpidr、kernel_only、branch。"""
    mnemonic = instr.mnemonic
    if mnemonic.startswith(LOADS):
        return "load"
    if mnemonic.startswith(STORES):
        return "store"
    if mnemonic == "mrs":
        return "mrs_tpidr" if instr.operands.rstrip().endswith("tpidr_el0") else "kernel_only"
    if mnemonic in KERNEL_ONLY:
        return "kernel_only"
    if mnemonic.split(".", 1)[0] in BRANCHES:
        return "branch"
    return "alu"


def _norm(reg: str):
    if reg in ("sp", "wsp"):
        return "sp"
    if reg.startswith("w") and reg[1:].isdigit():
        return "x" + reg[1:]
    if reg.startswith("x") and reg[1:].isdigit():
        return reg
    return None


def _var(reg: str) -> str:
    """寄存器在生成的用例里对应的变量名。"""
    return f"v_{reg}"


def _split(operands: str) -> list:
    return [part.strip() for part in operands.split(",") if part.strip()]


def _reg_operands(instr: kernel.Instr) -> list:
    """方括号之前的操作数：装载的目的寄存器，或存储的源寄存器。"""
    return _split(instr.operands.split("[", 1)[0])


def _memory(instr: kernel.Instr):
    """内存操作数：返回 (基址寄存器, 立即数, 索引寄存器或 None, 扩展方式, 移位量)。"""
    match = _MEM_RE.search(instr.operands)
    if not match:
        return None
    base = _norm(match.group(1))
    imm = int(match.group(2)) if match.group(2) else 0
    index = _norm(match.group(3)) if match.group(3) else None
    return base, imm, index, match.group(4), match.group(5)


def _width(operand: str, vector: bool) -> str:
    if vector:
        return "%q"
    return "%w" if operand.startswith("w") else "%"


def _address(base_slot: int, imm: int, index_slot, extend, amount) -> str:
    text = f"[%{base_slot}"
    if imm:
        text += f", #{imm}"
    if index_slot is not None and extend is None:
        text += f", %{index_slot}"                 # 不带扩展方式和移位的寄存器偏移
    elif index_slot is not None:
        modifier = "%w" if extend in ("sxtw", "uxtw") else "%"
        text += f", {modifier}{index_slot}, {extend} #{amount}"
    return text + "]"


def _text(instr: kernel.Instr) -> str:
    return (instr.raw or f"{instr.mnemonic} {instr.operands}").strip()


def _unsupported(instr: kernel.Instr) -> bool:
    return classify(instr) not in ("load", "store", "alu", "mrs_tpidr") or bool(_WRITEBACK_RE.search(instr.operands))


def _template(instr: kernel.Instr) -> tuple:
    """返回 (role, code)；不支持的指令抛 ValueError，消息是这条指令的文本。"""
    if _unsupported(instr):
        raise ValueError(_text(instr))
    kind = classify(instr)
    operands = _split(instr.operands)
    if kind == "mrs_tpidr":
        return "pinned", f'asm volatile("mrs %0, tpidr_el0" : "=r"({_var(_norm(operands[0]))}));'
    if kind in ("load", "store"):
        memory = _memory(instr)
        if memory is None or memory[0] is None:
            raise ValueError(_text(instr))
        base, imm, index, extend, amount = memory
        registers = _reg_operands(instr)                       # 装载的目的寄存器，或存储的源寄存器
        if not registers:
            raise ValueError(_text(instr))
        vector = any(_VECTOR_RE.match(op) for op in registers)
        values = ", ".join(f"{_width(op, vector)}{number}" for number, op in enumerate(registers))
        if kind == "load":
            if any(_norm(op) is None for op in registers):
                raise ValueError(_text(instr))        # 装载到零寄存器：结果没有地方保存，按不支持的指令处理
            outs = ", ".join(f'"{"=w" if vector else "=r"}"({_var(_norm(op))})' for op in registers)
            sources = [base] + ([index] if index else [])
            # 同一个变量不能既做输出又做输入：既是基址又是目的的寄存器先复制到临时变量
            destinations = [_norm(op) for op in registers]
            copies, ins_parts = [], []
            for reg in sources:
                if reg in destinations:
                    copies.append(f"uint64_t v_in_{reg} = v_{reg};")
                    ins_parts.append(f'"r"(v_in_{reg})')
                else:
                    ins_parts.append(f'"r"({_var(reg)})')
            ins = ", ".join(ins_parts)
            address = _address(len(registers), imm, len(registers) + 1 if index else None, extend, amount)
            code = (" ".join(copies) + " " if copies else "") + \
                f'asm volatile("{instr.mnemonic} {values}, {address}" : {outs} : {ins} : "memory");'
        else:
            # 源操作数是零寄存器（xzr、wzr）时没有对应的变量，直接给一个值为 0 的输入
            sources = [(_var(_norm(op)) if _norm(op) else "0") for op in registers] \
                + [_var(base)] + ([_var(index)] if index else [])
            ins = ", ".join(f'"r"({source})' for source in sources)
            address = _address(len(registers), imm, len(registers) + 1 if index else None, extend, amount)
            code = f'asm volatile("{instr.mnemonic} {values}, {address}" : : {ins} : "memory");'
        return "pinned", code
    # 整数运算指令
    mnemonic = instr.mnemonic
    destination = _norm(operands[0]) if operands else None
    if destination is None:
        raise ValueError(_text(instr))
    target = f'"=r"({_var(destination)})'
    # 32 位寄存器（w）的运算按 32 位形式钉住：操作数写成 %wN，只看源寄存器的低 32 位，
    # 写入结果时高 32 位清零，与原指令一致
    form = "%w" if operands[0].startswith("w") else "%"
    if mnemonic == "mov" and len(operands) == 2:
        source = operands[1]
        if source.startswith("#"):
            value = source[1:]
            if form == "%w":
                value = f"(uint64_t)(uint32_t)({value})"
            return "cpp", f"{_var(destination)} = {value};"
        if _norm(source):
            return "pinned", f'asm volatile("mov {form}0, {form}1" : {target} : "r"({_var(_norm(source))}));'
        raise ValueError(_text(instr))
    if mnemonic in ALU3 and len(operands) == 3 and _norm(operands[1]):
        if operands[2].startswith("#"):
            return "pinned", (f'asm volatile("{mnemonic} {form}0, {form}1, {operands[2]}" : {target} '
                              f': "r"({_var(_norm(operands[1]))}));')
        if _norm(operands[2]):
            return "pinned", (f'asm volatile("{mnemonic} {form}0, {form}1, {form}2" : {target} '
                              f': "r"({_var(_norm(operands[1]))}), "r"({_var(_norm(operands[2]))}));')
    if (mnemonic in ALU3 and len(operands) == 4 and _norm(operands[1]) and _norm(operands[2])
            and operands[3].startswith(("lsl", "lsr", "asr", "ror"))):
        return "pinned", (f'asm volatile("{mnemonic} {form}0, {form}1, {form}2, {operands[3]}" : {target} '
                          f': "r"({_var(_norm(operands[1]))}), "r"({_var(_norm(operands[2]))}));')
    raise ValueError(_text(instr))


def reads(instr: kernel.Instr) -> list:
    """这条指令读到的 64 位通用寄存器，按出现顺序。"""
    return _reads(instr)


def writes(instr: kernel.Instr) -> list:
    """这条指令写入的 64 位通用寄存器。"""
    return _writes(instr)


def memory(instr: kernel.Instr):
    """内存操作数，见 _memory。"""
    return _memory(instr)


def stored(instr: kernel.Instr) -> list:
    """存储指令写进内存的寄存器（64 位名）；不是存储指令时为空列表。"""
    if classify(instr) != "store":
        return []
    return [reg for reg in (_norm(op) for op in _reg_operands(instr)) if reg]


def is_plain_load64(instr: kernel.Instr) -> bool:
    """是不是可以加宽的装载：用 ldr 或 ldur 把一个 64 位数读进一个 x 寄存器，基址不带写回，
    并且目的寄存器不是基址或索引寄存器。只有这种装载可以改成一次读 16 个字节。"""
    if classify(instr) != "load" or instr.mnemonic not in ("ldr", "ldur") or _WRITEBACK_RE.search(instr.operands):
        return False
    memory = _memory(instr)
    registers = _reg_operands(instr)
    if memory is None or memory[0] is None or len(registers) != 1:
        return False
    destination = _norm(registers[0])
    return (destination is not None and registers[0].startswith("x")
            and destination not in (memory[0], memory[2]))


def c_address(instr: kernel.Instr) -> str:
    """这条访存指令的地址，用模型变量（m_ 前缀）写成的 C++ 表达式。"""
    memory = _memory(instr)
    if memory is None or memory[0] is None:
        raise ValueError(_text(instr))
    return _c_address(memory)


def v_address(instr: kernel.Instr) -> str:
    """这条访存指令的地址，用钉住一路的变量（v_ 前缀）写成的 C++ 表达式。
    只用于目的寄存器不是基址或索引寄存器的装载（见 is_plain_load64）。"""
    base, imm, index, extend, amount = _memory(instr)
    text = f"v_{base}"
    if imm:
        text += f" + {imm}"
    if index:
        reg = f"v_{index}"
        if extend == "sxtw":
            term = f"((int64_t)(int32_t){reg} << {amount})"
        elif extend == "uxtw":
            term = f"((uint64_t)(uint32_t){reg} << {amount})"
        elif extend == "lsl":
            term = f"({reg} << {amount})"
        elif extend == "sxtx":
            term = f"((int64_t){reg} << {amount})"
        elif extend is None:
            term = reg                  # 不带扩展和移位的寄存器偏移
        else:
            raise ValueError(f"不支持的索引扩展方式: {extend}")
        text += f" + {term}"
    return text


_ALU_OPERATORS = {"add": "+", "sub": "-", "orr": "|", "and": "&", "eor": "^", "lsl": "<<", "lsr": ">>"}
_REGISTER_RE = re.compile(r"\b([xwqdszh])(\d+)\b|\b(wsp|sp)\b")


def register_shape(match) -> str:
    """寄存器在指令形状里的写法：64 位和向量寄存器写成 r，32 位寄存器写成 wr。
    32 位形式的指令只看源寄存器的低 32 位、结果的高 32 位清零，与 64 位形式不是同一条指令，核对时不能混同。"""
    return "wr" if match.group(1) == "w" else "r"


def shape(instr: kernel.Instr) -> str:
    """指令的形状：助记符加上操作数，寄存器编号统一写成 r（32 位寄存器写成 wr）。
    寄存器编号不同、形状相同的指令算同一种。"""
    operands = _REGISTER_RE.sub(register_shape, instr.operands)
    return f"{instr.mnemonic} {operands}".rstrip()


def widened_load_shape() -> str:
    """16 字节读取版本的装载指令的形状：内联汇编是 `ldr %q0, [%1]`，
    反汇编出来是一条 ldr 向量寄存器、基址寄存器，形状是 "ldr r, [r]"。"""
    return shape(kernel.Instr(addr=0, mnemonic="ldr", operands="q0, [x0]", raw=""))


_ACCESS_BYTES = {"uint8_t": 1, "uint16_t": 2, "uint32_t": 4, "uint64_t": 8}
_SIGNED_ACCESS = {"ldrsb": "int8_t", "ldrsh": "int16_t", "ldrsw": "int32_t", "ldpsw": "int32_t"}


def _access_type(instr: kernel.Instr) -> str:
    """按助记符和寄存器名判断这次访存读写的宽度。"""
    mnemonic = instr.mnemonic
    registers = _reg_operands(instr)
    if mnemonic.startswith(("ldrb", "strb", "ldrsb")):
        return "uint8_t"
    if mnemonic.startswith(("ldrh", "strh", "ldrsh")):
        return "uint16_t"
    if mnemonic.startswith(("ldrsw", "ldpsw")):
        return "uint32_t"                # 读 4 个字节再符号扩展到 64 位寄存器
    if registers and registers[0].startswith("w"):
        return "uint32_t"
    return "uint64_t"


def _c_address(memory_operand) -> str:
    base, imm, index, extend, amount = memory_operand
    text = f"m_{base}"
    if imm:
        text += f" + {imm}"
    if index:
        reg = f"m_{index}"
        if extend == "sxtw":
            term = f"((int64_t)(int32_t){reg} << {amount})"
        elif extend == "uxtw":
            term = f"((uint64_t)(uint32_t){reg} << {amount})"
        elif extend == "lsl":
            term = f"({reg} << {amount})"
        elif extend == "sxtx":
            term = f"((int64_t){reg} << {amount})"
        elif extend is None:
            term = reg                  # 不带扩展和移位的寄存器偏移
        else:
            raise ValueError(f"不支持的索引扩展方式: {extend}")
        text += f" + {term}"
    return text


def _shifted_register(right: str, register: str, modifier: str, narrow: bool) -> str:
    """移位形式的第二个源操作数（例如 x2, asr #1）。lsl、lsr 是普通移位；asr 是算术右移，左边补符号位；
    ror 是循环右移。32 位形式只在低 32 位里移位。right 是已经截到 32 位的写法，register 是完整的 64 位写法。"""
    shift, amount_text = modifier.split()
    amount = int(amount_text[1:])
    if shift in ("lsl", "lsr"):
        return f"({right} {_ALU_OPERATORS[shift]} {amount})"
    if shift == "asr":
        if narrow:
            return f"(uint32_t)((int32_t)(uint32_t)({register}) >> {amount})"
        return f"(uint64_t)((int64_t)({register}) >> {amount})"
    if shift == "ror" and amount:
        if narrow:
            return f"(({right} >> {amount}) | ({right} << {32 - amount}))"
        return f"(({register} >> {amount}) | ({register} << {64 - amount}))"
    return right                      # ror #0 等于没有移位


def model_code(instr: kernel.Instr) -> str:
    """与这条指令等价的纯 C++ 计算，操作的是 m_ 前缀的模型变量。

    黄金值由这些语句从同样的输入算出，与钉住的汇编指令走的不是同一条路。
    不支持的指令抛 ValueError。
    """
    text = _text(instr)
    kind = classify(instr)
    operands = _split(instr.operands)
    if kind in ("load", "store"):
        memory_operand = _memory(instr)
        if memory_operand is None or memory_operand[0] is None:
            raise ValueError(text)
        access = _access_type(instr)
        registers = _reg_operands(instr)
        if kind == "load":
            statements = []
            base, imm, index, extend, amount = memory_operand
            signed = _SIGNED_ACCESS.get(instr.mnemonic)       # ldrsb、ldrsh、ldrsw：读出的值带符号扩展
            # ldp 的第二个寄存器读的是紧挨着下一个同样宽度的值：间隔是一次访问的字节数
            addresses = [_c_address((base, imm + _ACCESS_BYTES[access] * number, index, extend, amount))
                         for number in range(len(registers))]
            prefix = ""
            if len(registers) > 1 and any(_norm(reg) in (base, index) for reg in registers):
                # 目的寄存器同时是基址或索引寄存器（例如 ldp w0, w1, [x0]）：硬件用原来的寄存器值计算所有地址。
                # 模型是逐句赋值的，必须先把地址都算出来，否则后面的地址会从已经写入的数据值那里算
                prefix = ("uint64_t " + ", ".join(f"fe_addr{number} = ({address})"
                                                  for number, address in enumerate(addresses)) + "; ")
                addresses = [f"fe_addr{number}" for number in range(len(registers))]
            for reg, address in zip(registers, addresses):
                value = f"*({signed or access} *)(uintptr_t)({address})"
                if signed:
                    # 符号扩展到 64 位；目的是 32 位寄存器时只扩展到 32 位，高 32 位清零
                    value = (f"(uint64_t)(uint32_t)(int32_t){value}" if reg.startswith("w")
                             else f"(uint64_t)(int64_t){value}")
                statements.append(f"m_{_norm(reg)} = {value};")
            return prefix + " ".join(statements)
        base, imm, index, extend, amount = memory_operand
        statements = []
        for number, reg in enumerate(registers):
            # stp 的第二个寄存器写到紧挨着下一个同样宽度的位置
            source = f"m_{_norm(reg)}" if _norm(reg) else "0"     # 零寄存器：存进去的是 0
            if access != "uint64_t":
                source = f"({access}){source}"
            statements.append(f"*({access} *)(uintptr_t)"
                              f"({_c_address((base, imm + _ACCESS_BYTES[access] * number, index, extend, amount))}) = {source};")
        return " ".join(statements)
    if kind == "mrs_tpidr":
        return f'asm volatile("mrs %0, tpidr_el0" : "=r"(m_{_norm(operands[0])}));'
    if kind != "alu":
        raise ValueError(text)
    mnemonic = instr.mnemonic
    destination = _norm(operands[0])
    if destination is None:
        raise ValueError(text)
    # 32 位寄存器（w）的运算：源操作数先截到 32 位，按 32 位计算，结果的高 32 位清零。
    # 右移必须先截再移：64 位的值直接右移，高 32 位的比特会移进来
    narrow = operands[0].startswith("w")
    keep = (lambda text_: f"(uint64_t)(uint32_t)({text_})") if narrow else (lambda text_: text_)
    low = (lambda text_: f"(uint32_t)({text_})") if narrow else (lambda text_: text_)
    if mnemonic == "mov":
        source = operands[1]
        return f"m_{destination} = {keep(source[1:] if source.startswith('#') else 'm_' + _norm(source))};"
    if mnemonic in _ALU_OPERATORS:
        left = _norm(operands[1])
        if operands[2].startswith("#"):
            right = operands[2][1:]
        elif _norm(operands[2]):
            right = low(f"m_{_norm(operands[2])}")
            if len(operands) == 4:
                right = _shifted_register(right, f"m_{_norm(operands[2])}", operands[3], narrow)
        else:
            raise ValueError(text)
        return f"m_{destination} = {keep(low('m_' + left) + ' ' + _ALU_OPERATORS[mnemonic] + ' ' + right)};"
    raise ValueError(text)


def _reads(instr: kernel.Instr) -> list:
    kind = classify(instr)
    operands = _split(instr.operands)
    read = []
    if kind in ("load", "store"):
        memory = _memory(instr)
        if memory:
            read += [reg for reg in (memory[0], memory[2]) if reg]
        if kind == "store":
            read += [reg for reg in (_norm(op) for op in _reg_operands(instr)) if reg]
    elif kind == "alu" and len(operands) >= 2:
        read += [reg for reg in (_norm(op) for op in operands[1:] if not op.startswith("#")) if reg]
    seen, ordered = set(), []
    for reg in read:
        if reg not in seen:
            seen.add(reg)
            ordered.append(reg)
    return ordered


def _writes(instr: kernel.Instr) -> list:
    kind = classify(instr)
    operands = _split(instr.operands)
    if kind == "load":
        return [reg for reg in (_norm(op) for op in _reg_operands(instr)) if reg]
    if kind == "alu":
        first = _norm(operands[0]) if operands else None
        return [first] if first else []
    return []


def _drop_dead(instructions: list) -> list:
    """去掉结果没有被后续指令读取的指令；最后一条指令的结果由测试收集，总是保留。"""
    if not instructions:
        return []
    # 最后一条指令读到的寄存器必须是活的：它的结果由测试收集
    live = set(_reads(instructions[-1]))
    kept = [instructions[-1]]
    for instr in reversed(instructions[:-1]):
        writes = set(_writes(instr))
        if not writes or writes & live:
            kept.append(instr)
            live -= writes
        live.update(_reads(instr))
    kept.reverse()
    return kept


def lift_window(analysis) -> LiftResult:
    """把分析结果里的嫌疑指令序列转写为 C++ 负载。

    范围是从第一条嫌疑指令到出错指令。范围里遇到分支、调用或只能在内核态执行的指令时，
    把它和它之前的指令丢弃，从它之后重新开始。
    """
    window = analysis.window
    if analysis.victim is None:
        return LiftResult("skip", "没有出错指令，无法转写")
    victim_index = next((i for i, instr in enumerate(window) if instr.addr == analysis.victim.addr), None)
    if victim_index is None:
        return LiftResult("skip", "窗口里没有出错指令")
    if analysis.suspects:
        start_addr = analysis.suspects[0].addr          # 排在最前的嫌疑指令
    else:
        start_addr = window[victim_index - 1].addr if victim_index > 0 else window[victim_index].addr
    start_index = next((i for i, instr in enumerate(window) if instr.addr == start_addr), victim_index)
    kept, truncated, dropped = [], False, None
    for instr in window[start_index:victim_index + 1]:
        # 分支、调用、只能在内核态执行的指令，以及现在还不会转写的指令：都是一道边界，
        # 把它和它之前的指令全部丢弃，从它之后重新开始
        try:
            role, code = ("boundary", None) if classify(instr) in ("branch", "kernel_only") \
                else _template(instr)
        except ValueError:
            role, code = "boundary", None
        if role == "boundary":
            kept, truncated, dropped = [], True, instr
            continue
        kept.append((instr, role, code))
    if not kept:
        return LiftResult("skip", f"无法转写：{_text(dropped) if dropped else ''}".strip())
    items = []
    for instr in _drop_dead([entry[0] for entry in kept]):
        index = next(i for i, entry in enumerate(kept) if entry[0] is instr)
        items.append(LiftItem(instr=instr, role=kept[index][1], code=kept[index][2], inputs=_reads(instr)))
    first_load = next((item for item in items if classify(item.instr) == "load"), items[0])
    return LiftResult("truncated" if truncated else "ok", "", items,
                      expect_instr=first_load.instr.mnemonic)
