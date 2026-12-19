#!/usr/bin/env python3
"""把内核日志切成一条条记录（可幸存、致命、其他告警、无法识别）。"""
from __future__ import annotations

import dataclasses
import enum
import pathlib
import re

_TS_RE = re.compile(r"^\[\s*(\d+\.\d+)\]\s?(.*)$")
_SYSLOG_RE = re.compile(r"^[A-Z][a-z]{2}\s+\d{1,2}\s\d\d:\d\d:\d\d\s\S+\s(?:kernel:\s)?(.*)$")
_ISO_RE = re.compile(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?(?:[+-]\d\d:\d\d|Z)?\s+\S+\s(?:kernel:\s)?(.*)$")
_BADMODE_RE = re.compile(r"Bad mode in \w+ handler detected on CPU(\d+)")
_FRAME_RE = re.compile(r"([A-Za-z_][\w.]*)\+0x([0-9a-f]+)/0x([0-9a-f]+)")
_SPURIOUS_RE = re.compile(r"Ignoring spurious kernel (?:translation )?fault at virtual address ([0-9a-f]{8,16})")
_PAGING_RE = re.compile(r"Unable to handle kernel (?:paging request|access) at virtual address ([0-9a-f]{8,16})")
_OOPS_RE = re.compile(r"Internal error: Oops: ([0-9a-f]{8,16})")
_WARN_FAULT_RE = re.compile(r"WARNING: CPU: (\d+) PID: (\d+) at arch/arm64/mm/fault\.c:\d+ (.*)")
_WARN_RE = re.compile(r"WARNING: CPU: (\d+) PID: (\d+) at (\S+) (.*)")
# 进程名里可以有空格（如 “rs:main Q:Reg”），到 Kdump: 或 Tainted: 之前为止
_CPU_RE = re.compile(r"CPU: (\d+) PID: (\d+) Comm: (.*?)\s+(?:Kdump:|Tainted:|Not tainted)")
_RELEASE_RE = re.compile(r"(\d+\.\d+\.\d+[\w.\-]*\.aarch64)(?: #\d+)?")
_PC_RE = re.compile(r"^pc :\s*(?:\[<([0-9a-f]+)>\]\s*)?(.*)$")
_SP_RE = re.compile(r"^sp :\s*([0-9a-f]+)")
_ESR_RE = re.compile(r"\bESR = 0x([0-9a-f]+)")
_WNR_RE = re.compile(r"\bWnR = (\d)")
_REG_RE = re.compile(r"\b(x\d+)\s*:\s*([0-9a-f]{16})")
_CODE_RE = re.compile(r"^Code:\s*(.*)$")
_END_MARKERS = ("---[ end trace", "Starting crashdump kernel", "Bye!")


class RecKind(enum.Enum):
    SURVIVABLE = "可幸存记录"
    OOPS = "致命记录"
    OTHER_WARN = "其他告警"
    UNKNOWN = "无法识别"


@dataclasses.dataclass
class Record:
    """一条从日志里切出来的记录。"""

    kind: RecKind
    source: pathlib.Path
    line_no: int
    timestamp: float | None = None
    cpu: int | None = None
    pid: int | None = None
    comm: str | None = None
    kernel_release: str | None = None
    pc_sym: str | None = None
    pc_addr: int | None = None
    sp: int | None = None
    regs: dict = dataclasses.field(default_factory=dict)
    esr: int | None = None
    far: int | None = None
    wnr: bool | None = None
    trace: list = dataclasses.field(default_factory=list)
    code_words: list = dataclasses.field(default_factory=list)
    spurious_addr: int | None = None
    complete: bool = False
    text: str = ""
    notes: list = dataclasses.field(default_factory=list)


def strip_prefix(line: str):
    """去掉行首叠着的各层前缀（syslog 前缀、journalctl 导出的时间、内核时间戳），返回 (内核时间戳或 None, 正文)。"""
    timestamp, body = None, line
    while True:
        match = _TS_RE.match(body)
        if match:
            timestamp = float(match.group(1)) if timestamp is None else timestamp
            body = match.group(2)
            continue
        match = _SYSLOG_RE.match(body) or _ISO_RE.match(body)
        if match:
            body = match.group(1)
            continue
        return timestamp, body


def _is_trigger(body: str) -> bool:
    return bool(_SPURIOUS_RE.search(body) or _PAGING_RE.search(body)
                or _OOPS_RE.search(body) or _WARN_RE.match(body) or _BADMODE_RE.search(body))


def _classify(bodies) -> RecKind:
    text_lines = list(bodies)
    if any(_PAGING_RE.search(line) or _OOPS_RE.search(line) or _BADMODE_RE.search(line)
           for line in text_lines):
        return RecKind.OOPS
    if any(_SPURIOUS_RE.search(line) or _WARN_FAULT_RE.match(line) for line in text_lines):
        return RecKind.SURVIVABLE
    if any(_WARN_RE.match(line) for line in text_lines):
        return RecKind.OTHER_WARN
    return RecKind.UNKNOWN


def _build(bodies, raw_lines, source, line_no, timestamp) -> Record:
    kind = _classify(bodies)
    record = Record(kind=kind, source=source, line_no=line_no, timestamp=timestamp,
                    text="\n".join(raw_lines))
    # 块里可能出现不止一份寄存器现场：别的核的打印与这条记录逐行交织时，
    # 每份现场都按同样的顺序打印寄存器，所以同一个寄存器的第 i 个值属于第 i 份现场
    dumps = []
    for line in bodies:
        match = _CPU_RE.search(line)
        if match:
            dumps.append({"cpu": int(match.group(1)), "pid": int(match.group(2)),
                          "comm": match.group(3), "pc": None, "sp": None, "regs": {}})
        current = dumps[-1] if dumps else None
        match = _PC_RE.match(line)
        if match:
            for dump in dumps:
                if dump["pc"] is None:
                    dump["pc"] = match.group(2).strip() or None
                    dump["pc_addr"] = int(match.group(1), 16) if match.group(1) else None
                    break
        match = _SP_RE.match(line)
        if match:
            for dump in dumps:
                if dump["sp"] is None:
                    dump["sp"] = int(match.group(1), 16)
                    break
        if current is not None:
            for reg, value in _REG_RE.findall(line):
                current["regs"][reg] = int(value, 16)
        match = _ESR_RE.search(line)
        if match:
            record.esr = int(match.group(1), 16)
        match = _WNR_RE.search(line)
        if match:
            record.wnr = match.group(1) == "1"
        match = _CODE_RE.match(line)
        if match:
            record.code_words = [word.strip("()") for word in match.group(1).split()]
    for line in bodies:
        match = _RELEASE_RE.search(line)
        if match:
            record.kernel_release = match.group(1)
            break
    for line in bodies:
        match = _PAGING_RE.search(line)
        if match:
            record.far = int(match.group(1), 16)
            break
    for line in bodies:
        match = _SPURIOUS_RE.search(line)
        if match:
            record.spurious_addr = int(match.group(1), 16)
            if record.far is None:
                record.far = record.spurious_addr
            break
    in_trace = False
    for line in bodies:
        if line.startswith("Call trace:"):
            in_trace = True
            continue
        if in_trace:
            match = _FRAME_RE.search(line)
            if match:
                record.trace.append(f"{match.group(1)}+0x{match.group(2)}/0x{match.group(3)}")
    if dumps:
        chosen = dumps[-1]                       # 只有一份现场时就是它
        if len(dumps) > 1 and record.far is not None:
            # 交织时按出错地址挑：致命运氧记录的现场里 x21 就是出错地址
            for dump in dumps:
                if dump["regs"].get("x21") == record.far:
                    chosen = dump
                    break
            else:
                for dump in dumps:
                    if dump["regs"].get("x21") == record.spurious_addr:
                        chosen = dump
                        break
            record.notes.append(f"这条记录里交织着 {len(dumps)} 个核的打印，"
                               f"按出错地址选用了 CPU {chosen['cpu']} 的寄存器现场")
        record.cpu, record.pid, record.comm = chosen["cpu"], chosen["pid"], chosen["comm"]
        record.pc_sym, record.pc_addr = chosen["pc"], chosen.get("pc_addr")
        record.sp, record.regs = chosen["sp"], chosen["regs"]
    # 标题行就能确定类别的记录（致命记录，或带 spurious 行的可幸存记录），即使字段残缺也保留类别，
    # 只标为不完整；仅凭一行告警标题、又没有 "CPU: … PID: … Comm:" 行的块，只能算无法识别
    identifiable = (kind is RecKind.OOPS
                    or (kind is RecKind.SURVIVABLE and record.spurious_addr is not None))
    if not identifiable and record.cpu is None:
        record.kind = RecKind.UNKNOWN
        kind = RecKind.UNKNOWN
    record.complete = (kind != RecKind.UNKNOWN and record.cpu is not None
                       and record.pc_sym is not None and bool(record.regs) and bool(record.trace))
    return record


def _merge_split_fatal(records: list) -> list:
    """同一次致命事故的碎片合并为一条。出错地址行（以及插在中间的别的告警的碎片）之后
    才出现 Oops 标题和寄存器现场时，把前面的碎片并进后面那条记录。"""
    merged = []
    for record in records:
        index = len(merged) - 1
        while index >= 0 and merged[index].kind is RecKind.UNKNOWN:
            index -= 1
        if (index >= 0 and record.kind is RecKind.OOPS):
            previous = merged[index]
            fragment = (previous.kind is RecKind.OOPS and previous.cpu is None
                        and not previous.complete
                        and (record.far is None or previous.far is None or previous.far == record.far))
            if fragment:
                record.text = previous.text + "\n" + record.text
                record.line_no = previous.line_no
                if record.timestamp is None:
                    record.timestamp = previous.timestamp
                for name in ("far", "esr", "wnr"):
                    if getattr(record, name) is None:
                        setattr(record, name, getattr(previous, name))
                del merged[index:]
        merged.append(record)
    return merged


def parse(text: str, source: pathlib.Path) -> list:
    """把一份日志文本切成记录。同一文件里可能有多条，顺序保持。"""
    records = []
    current = None            # (line_no, timestamp, [(body, raw), ...])

    def flush():
        nonlocal current
        if current is not None:
            line_no, timestamp, lines = current
            records.append(_build([body for body, _ in lines], [raw for _, raw in lines],
                                  source, line_no, timestamp))
            current = None

    for number, raw in enumerate(text.splitlines(), start=1):
        timestamp, body = strip_prefix(raw)
        if _is_trigger(body):
            starts_new = True
            if current is not None:
                bodies = [body_ for body_, _ in current[2]]
                first_body = bodies[0]
                has_warning = any(_WARN_RE.match(body_) for body_ in bodies)
                has_cpu_line = any(_CPU_RE.search(body_) for body_ in bodies)
                if not has_cpu_line:
                    # 同一次事件的相邻触发行并入同一个块：
                    # spurious 行 + 故障处理函数的 WARNING；出错地址行 + Oops 标题行
                    if (_SPURIOUS_RE.search(first_body) and _WARN_FAULT_RE.match(body)
                            and not has_warning):
                        starts_new = False
                    elif ((_PAGING_RE.search(first_body) or _OOPS_RE.search(first_body))
                          and (_PAGING_RE.search(body) or _OOPS_RE.search(body))):
                        starts_new = False
            if starts_new:
                flush()
                current = (number, timestamp, [])
        if current is not None:
            current[2].append((body, raw))
            # 空行不结束一条记录：与别的核的打印交织时，寄存器现场中间会出现空行
            if any(body.startswith(marker) for marker in _END_MARKERS):
                flush()
    flush()
    return _merge_split_fatal(records)


def _dedup_key(record: Record):
    # 记录的身份 = 类别、核、进程、出错位置、内核版本，再加上寄存器现场。没有现场时退回到
    # 内核时间戳，并且只在同一个文件之内去重。
    base = (record.kind, record.cpu, record.pid, record.comm, record.pc_sym or record.far,
            record.kernel_release)
    if record.regs or record.sp is not None:
        return base + (tuple(sorted(record.regs.items())), record.sp)
    if record.timestamp is not None:
        return base + (record.timestamp,)
    return base + (None, record.source)


def _same_incident(first: Record, second: Record) -> bool:
    """身份相同的两条记录是不是同一次事故。同一次开机里，同一个进程周期性地在同一个地址
    出错时，寄存器现场可以一模一样，所以同一个文件里内核时间戳不同的记录是不同的事故。"""
    if first.source != second.source:
        return True                     # 转储日志和内核日志里各有一条
    if first.timestamp is None or second.timestamp is None:
        return True
    return first.timestamp == second.timestamp


def dedup(records: list) -> list:
    """去重，保留每组里的第一条。"""
    groups = {}
    kept = []
    for record in records:
        key = _dedup_key(record)
        if any(_same_incident(earlier, record) for earlier in groups.get(key, [])):
            continue
        groups.setdefault(key, []).append(record)
        kept.append(record)
    return kept


def source_label(path) -> str:
    """报告和用例文件头里文件的叫法。每个转储目录里都有一份 vmcore-dmesg.txt，
    只写文件名分不清记录来自哪一次转储，所以带上转储目录名；其他文件照旧只写文件名。"""
    path = pathlib.Path(path)
    if path.name.startswith("vmcore-dmesg") and path.parent.name not in ("", "/", path.name):
        return f"{path.parent.name}/{path.name}"
    return path.name
