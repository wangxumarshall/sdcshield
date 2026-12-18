#!/usr/bin/env python3
"""把内核日志切成一条条记录（可幸存、致命、其他告警、无法识别）。"""
from __future__ import annotations

import dataclasses
import enum
import pathlib
import re

_TS_RE = re.compile(r"^\[\s*(\d+\.\d+)\]\s?(.*)$")
_SYSLOG_RE = re.compile(r"^[A-Z][a-z]{2}\s+\d{1,2}\s\d\d:\d\d:\d\d\s\S+\s(?:kernel:\s)?(.*)$")
_FRAME_RE = re.compile(r"([A-Za-z_][\w.]*)\+0x([0-9a-f]+)/0x([0-9a-f]+)")
_SPURIOUS_RE = re.compile(r"Ignoring spurious kernel (?:translation )?fault at virtual address ([0-9a-f]{8,16})")
_PAGING_RE = re.compile(r"Unable to handle kernel (?:paging request|access) at virtual address ([0-9a-f]{8,16})")
_OOPS_RE = re.compile(r"Internal error: Oops: ([0-9a-f]{8,16})")
_WARN_FAULT_RE = re.compile(r"WARNING: CPU: (\d+) PID: (\d+) at arch/arm64/mm/fault\.c:\d+ (.*)")
_WARN_RE = re.compile(r"WARNING: CPU: (\d+) PID: (\d+) at (\S+) (.*)")
_CPU_RE = re.compile(r"CPU: (\d+) PID: (\d+) Comm: (\S+)")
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


def strip_prefix(line: str):
    """去掉内核时间戳或 syslog 前缀，返回 (时间戳或 None, 正文)。"""
    match = _TS_RE.match(line)
    if match:
        return float(match.group(1)), match.group(2)
    match = _SYSLOG_RE.match(line)
    if match:
        return None, match.group(1)
    return None, line


def _is_trigger(body: str) -> bool:
    return bool(_SPURIOUS_RE.search(body) or _PAGING_RE.search(body)
                or _OOPS_RE.search(body) or _WARN_RE.match(body))


def _classify(bodies) -> RecKind:
    text_lines = list(bodies)
    if any(_PAGING_RE.search(line) or _OOPS_RE.search(line) for line in text_lines):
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
    for line in bodies:
        match = _CPU_RE.search(line)
        if match:
            record.cpu, record.pid, record.comm = int(match.group(1)), int(match.group(2)), match.group(3)
            break
    for line in bodies:
        match = _RELEASE_RE.search(line)
        if match:
            record.kernel_release = match.group(1)
            break
    for line in bodies:
        match = _PC_RE.match(line)
        if match:
            record.pc_sym = match.group(2).strip() or None
            record.pc_addr = int(match.group(1), 16) if match.group(1) else None
        match = _SP_RE.match(line)
        if match:
            record.sp = int(match.group(1), 16)
        match = _ESR_RE.search(line)
        if match:
            record.esr = int(match.group(1), 16)
        match = _WNR_RE.search(line)
        if match:
            record.wnr = match.group(1) == "1"
        for reg, value in _REG_RE.findall(line):
            record.regs[reg] = int(value, 16)
        match = _CODE_RE.match(line)
        if match:
            record.code_words = [word.strip("()") for word in match.group(1).split()]
    in_trace = False
    for line in bodies:
        if line.startswith("Call trace:"):
            in_trace = True
            continue
        if in_trace:
            match = _FRAME_RE.search(line)
            if match:
                record.trace.append(f"{match.group(1)}+0x{match.group(2)}/0x{match.group(3)}")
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
    # 触发行匹配到了，但没有 "CPU: … PID: … Comm:" 行的块，只能算无法识别
    if record.cpu is None or (kind in (RecKind.OOPS, RecKind.SURVIVABLE) and record.pc_sym is None):
        record.kind = RecKind.UNKNOWN
        kind = RecKind.UNKNOWN
    record.complete = (kind != RecKind.UNKNOWN and record.cpu is not None
                       and record.pc_sym is not None and bool(record.regs) and bool(record.trace))
    return record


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
            if not body.strip() or any(body.startswith(marker) for marker in _END_MARKERS):
                flush()
    flush()
    return records


def _dedup_key(record: Record):
    return (record.kind, record.cpu, record.pid, record.comm, record.pc_sym or record.far,
            record.kernel_release)


def dedup(records: list) -> list:
    """同一条记录可能同时出现在转储日志和内核日志里：按关键字段去重，保留第一条。"""
    seen = set()
    kept = []
    for record in records:
        key = _dedup_key(record)
        if key not in seen:
            seen.add(key)
            kept.append(record)
    return kept
