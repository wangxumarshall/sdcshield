#!/usr/bin/env python3
"""普查：各类记录落在哪些核上，是否判定为核内故障；以及按开机分组。"""
from __future__ import annotations

import dataclasses

from . import records

DEFAULT_KINDS = (records.RecKind.SURVIVABLE, records.RecKind.OOPS)


@dataclasses.dataclass
class Census:
    """一组记录的 CPU 分布。concentrated 表示最多的那个核占比达到阈值。"""

    total: int = 0
    by_cpu: dict = dataclasses.field(default_factory=dict)
    top_cpu: int | None = None
    top_ratio: float = 0.0
    concentrated: bool = False


def census(records_, kinds=None, threshold: float = 0.9) -> Census:
    """统计指定类记录的 CPU 分布；kinds 为 None 时只看可幸存记录和致命记录。"""
    wanted = DEFAULT_KINDS if kinds is None else tuple(kinds)
    by_cpu = {}
    for record in records_:
        if record.kind in wanted and record.cpu is not None:
            by_cpu[record.cpu] = by_cpu.get(record.cpu, 0) + 1
    result = Census(total=sum(by_cpu.values()), by_cpu=dict(sorted(by_cpu.items())))
    if by_cpu:
        result.top_cpu = min(by_cpu, key=lambda cpu: (-by_cpu[cpu], cpu))
        result.top_ratio = by_cpu[result.top_cpu] / result.total
        result.concentrated = result.top_ratio >= threshold
    return result


def by_boot(records_) -> list:
    """按出现顺序分组：时间戳倒退就另起一次开机；没有时间戳的记录各自成组。"""
    groups = []
    previous = None
    for record in records_:
        new_group = (not groups or record.timestamp is None or previous is None
                     or record.timestamp < previous)
        if new_group:
            groups.append([])
        groups[-1].append(record)
        previous = record.timestamp
    return groups
