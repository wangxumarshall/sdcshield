#!/usr/bin/env python3
"""报告：逐条记录的分析表、整机普查、结构化汇总。"""
from __future__ import annotations

import json
import pathlib
import re

from . import analyze, census, records

KIND_LABELS = {
    records.RecKind.SURVIVABLE: "可幸存记录",
    records.RecKind.OOPS: "致命记录",
    records.RecKind.OTHER_WARN: "其他告警",
    records.RecKind.UNKNOWN: "无法识别",
}

ANALYSIS_HEADER = ("| 序号 | 来源文件 | 类型 | CPU | 进程 | 出错位置 | 出错地址形态 | 读写 "
                   "| 嫌疑指令 | 分类 | 用例名 |")


def _site(rec: records.Record, analysis) -> str:
    if analysis is not None and analysis.victim is not None:
        return analysis.victim.frame
    frame = analyze.trace_site(rec)
    return frame or rec.pc_sym or "—"


def _row(number: int, rec: records.Record, analysis) -> str:
    label = KIND_LABELS[rec.kind]
    if rec.kind is not records.RecKind.UNKNOWN and not rec.complete:
        label += "（不完整）"
    cpu = "—" if rec.cpu is None else str(rec.cpu)
    process = "—" if rec.comm is None else f"{rec.comm}({rec.pid})"
    form, read_write, suspect, family = "—", "—", "—", "—"
    if analysis is not None:
        form = analysis.far_form
        read_write = "未知" if analysis.wnr is None else ("写" if analysis.wnr else "读")
        if analysis.suspects:
            first = analysis.suspects[0]
            suspect = f"{first.addr:#x} {first.instr.mnemonic} {first.instr.operands}".rstrip()
        family = analysis.family or "—"
    cells = [str(number), records.source_label(rec.source), label, cpu, process, _site(rec, analysis),
             form, read_write, suspect, family, "—"]
    return "| " + " | ".join(cell.replace("|", "\\|") for cell in cells) + " |"


_OPERAND_REG_RE = re.compile(r"\b([xw]\d+|sp)\b")


def _window_lines(analysis) -> list:
    """出错指令前后的指令窗口，操作数里的寄存器尽量填上现场值。"""
    rec = analysis.record
    window = analysis.window
    if not window or analysis.victim is None:
        return []
    victim_index = next((i for i, instr in enumerate(window) if instr.addr == analysis.victim.addr), None)
    if victim_index is None:
        return []
    if analysis.suspects:
        start_addr = min(suspect.addr for suspect in analysis.suspects)
    else:
        start_addr = window[max(0, victim_index - 8)].addr
    lines = []
    for instr in window:
        if instr.addr < start_addr or instr.addr > analysis.victim.addr:
            continue
        values = []
        for name in _OPERAND_REG_RE.findall(instr.operands):
            key = "x" + name[1:] if name.startswith("w") else name
            value = rec.sp if key == "sp" else rec.regs.get(key)
            if value is not None and f"{key}=" not in " ".join(values):
                values.append(f"{key}={value:#x}")
        text = f"{instr.addr:#x}: {instr.mnemonic} {instr.operands}".rstrip()
        if instr.addr == analysis.victim.addr:
            text += "   ← 出错指令"
        elif analysis.suspects and instr.addr == analysis.suspects[0].addr:
            text += "   ← 嫌疑指令"
        lines.append(text + ("    " + " ".join(values) if values else ""))
    return lines


def _analysis_markdown(recs, analyses) -> str:
    by_id = {id(analysis.record): analysis for analysis in analyses}
    lines = ["# 逐条记录的分析", "", ANALYSIS_HEADER,
             "|---|---|---|---|---|---|---|---|---|---|---|"]
    details = []
    for number, rec in enumerate(recs, start=1):
        analysis = by_id.get(id(rec))
        lines.append(_row(number, rec, analysis))
        if analysis is None:
            continue
        items = [f"备注：{note}" for note in rec.notes + analysis.notes]
        items += [f"嫌疑 {rank}：{suspect.reason}" for rank, suspect in enumerate(analysis.suspects, start=1)]
        items += [f"寄存器关系：{item}" for item in analysis.register_math]
        items += [f"指令窗口：{line}" for line in _window_lines(analysis)]
        if items:
            details.append((number, rec, items))
    if details:
        lines += ["", "## 逐条备注", ""]
        for number, rec, items in details:
            lines += [f"### 第 {number} 条（{records.source_label(rec.source)}:{rec.line_no}）", ""] + \
                     [f"- {item}" for item in items] + [""]
    return "\n".join(lines) + "\n"


def escalation_chains(recs) -> list:
    """升级链：同一次开机、同一个核上，可幸存记录之后出现了致命记录。"""
    chains = []
    offset = 0
    for boot, group in enumerate(census.by_boot(recs), start=1):
        numbers = list(range(offset + 1, offset + len(group) + 1))
        offset += len(group)
        for position, rec in enumerate(group):
            if rec.kind is not records.RecKind.OOPS or rec.cpu is None or rec.timestamp is None:
                continue
            earlier = [numbers[i] for i, other in enumerate(group[:position])
                       if other.kind is records.RecKind.SURVIVABLE and other.cpu == rec.cpu
                       and other.timestamp is not None and other.timestamp <= rec.timestamp]
            if not earlier:
                continue
            first = group[earlier[0] - numbers[0]]
            span = rec.timestamp - first.timestamp if first.timestamp is not None else None
            listed = "、".join(str(number) for number in earlier)
            chains.append(f"- 第 {boot} 次开机，CPU {rec.cpu}：可幸存记录 第 {listed} 条 → 致命记录 第 {numbers[position]} 条"
                          + (f"（从第一次可幸存记录到致命记录 {span:.1f} 秒）" if span is not None else ""))
    return chains


def _census_markdown(recs, censuses, warnings) -> str:
    lines = ["# 整机普查", "", "| 记录类型 | 可读出 CPU 的条数 | CPU 分布 | 是否集中在一个核 |", "|---|---|---|---|"]
    names = {"fault": "可幸存记录 + 致命记录", "survivable": "可幸存记录", "fatal": "致命记录",
             "other": "其他告警"}
    for key, result in censuses.items():
        spread = "，".join(f"CPU {cpu}：{count}" for cpu, count in result.by_cpu.items()) or "—"
        verdict = "是" if result.concentrated else "否"
        lines.append(f"| {names.get(key, key)} | {result.total} | {spread} | {verdict} |")
    fault = censuses.get("fault")
    if fault is not None:
        if fault.total == 0:
            lines += ["", "没有可读出 CPU 的可幸存记录或致命记录，无法判断是否为核内故障。"]
        elif fault.concentrated:
            lines += ["", f"判定为核内故障：{fault.top_ratio:.0%} 的可幸存记录和致命记录落在 CPU {fault.top_cpu} 上。"]
        else:
            lines += ["", f"记录分散在多个核上（最多的 CPU {fault.top_cpu} 只占 {fault.top_ratio:.0%}），"
                          "默认不继续生成用例；加 --force 可以强制继续。"]
    groups = census.by_boot(recs)
    lines += ["", f"按开机分组：共 {len(groups)} 组，各组条数："
                  + "，".join(str(len(group)) for group in groups)]
    chains = escalation_chains(recs)
    lines += ["", f"## 升级链（可幸存记录之后出现致命记录）：{len(chains)} 条", ""]
    lines += chains or ["- 无"]
    unknown = [f"{records.source_label(rec.source)}:{rec.line_no}" for rec in recs if rec.kind is records.RecKind.UNKNOWN]
    lines += ["", f"无法识别的记录 {len(unknown)} 条" + ("：" + "，".join(unknown) if unknown else "")]
    incomplete = [f"{records.source_label(rec.source)}:{rec.line_no}" for rec in recs
                  if rec.kind is not records.RecKind.UNKNOWN and not rec.complete]
    lines += ["", f"不完整的记录 {len(incomplete)} 条（与其他内核打印交织或被截断，字段不可靠）"
                  + ("：" + "，".join(incomplete) if incomplete else "")]
    lines += ["", "## 读取失败的文件与警告", ""]
    lines += [f"- {warning}" for warning in warnings] or ["- 无"]
    return "\n".join(lines) + "\n"


def write_analysis(out_dir: pathlib.Path, recs, censuses, analyses, warnings=()) -> None:
    """写 analysis.md、census.md、summary.json 三个文件。"""
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "analysis.md").write_text(_analysis_markdown(recs, analyses), encoding="utf-8")
    (out_dir / "census.md").write_text(_census_markdown(recs, censuses, list(warnings)), encoding="utf-8")
    summary = {
        "records": [
            {
                "source": records.source_label(rec.source), "line": rec.line_no, "kind": KIND_LABELS[rec.kind],
                "cpu": rec.cpu, "pid": rec.pid, "comm": rec.comm, "kernel_release": rec.kernel_release,
                "complete": rec.complete, "far": None if rec.far is None else f"{rec.far:#x}",
                "site": _site(rec, None),
                "analysis": None if analysis is None else {
                    "far_form": analysis.far_form, "wnr": analysis.wnr, "family": analysis.family,
                    "source_type": analysis.source_type, "address_reg": analysis.address_reg,
                    "suspects": [
                        {"addr": f"{s.addr:#x}", "reg": s.bad_reg, "value": f"{s.bad_value:#x}",
                         "instruction": f"{s.instr.mnemonic} {s.instr.operands}".rstrip(), "rank": s.rank}
                        for s in analysis.suspects
                    ],
                    "notes": analysis.notes,
                },
            }
            for rec, analysis in zip(recs, analyses)
        ],
        "census": {
            key: {"total": result.total, "by_cpu": {str(cpu): count for cpu, count in result.by_cpu.items()},
                  "top_cpu": result.top_cpu, "top_ratio": result.top_ratio,
                  "concentrated": result.concentrated}
            for key, result in censuses.items()
        },
        "warnings": list(warnings),
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n",
                                          encoding="utf-8")


GENERATION_HEADER = ("| 用例名 | 类型 | 来源记录序号 | 编译 V1 | 注册 V2 | 运行 V3 | 注错一 V4 | 注错二 V5 "
                     "| 指令核对 V6 | 还原 V7 | 检出测试 | 结论 |")


def write_generation(out_dir: pathlib.Path, generated: list, skipped: list, failed: list) -> None:
    """写 generation.md：每个用例一行，列出各项检查的结果；另列跳过的记录和被删除的用例。"""
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    lines = ["# 用例生成结果", "", GENERATION_HEADER,
             "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for item in generated:
        gates = {result.gate: result for result in item.get("gates", [])}

        def cell(name: str) -> str:
            result = gates.get(name)
            if result is None:
                return "未运行"
            return "通过" if result.ok else "失败"

        kind = "钉住指令" if item.get("entry_kind") == "pinned" else "制造入口"
        if getattr(item.get("spec"), "widened", False):
            kind += "，16 字节读取"
        found = item.get("detection")
        if found is None:
            detection = "未做"
        elif found.verdict in ("有效", "未达标"):
            detection = f"{found.verdict}：报错 {found.fails} 次，用时 {found.seconds} 秒"
        else:
            detection = f"未完成：{found.detail}"
        if not item.get("kept"):
            conclusion = "删除"
        elif item.get("added"):
            conclusion = "保留，已加入 adapt 名单"
        else:
            conclusion = "保留"
        lines.append("| " + " | ".join([
            item.get("test_id", ""), kind, "，".join(str(number) for number in item.get("records", [])) or "—",
            *(cell(name) for name in ("V1", "V2", "V3", "V4", "V5", "V6", "V7")),
            detection, conclusion,
        ]) + " |")
        for result in item.get("gates", []):
            if not result.ok:
                lines.append(f"    - {result.gate}：{result.detail}")
    lines += ["", f"被删除的用例 {len(failed)} 个"
              + ("：" + "；".join(f"{test_id}（{reason}）" for test_id, reason in failed) if failed else "")]
    lines += ["", f"跳过的记录 {len(skipped)} 条"]
    lines += [f"- 第 {number} 条：{reason}" for number, reason in skipped]
    added = sorted(item["test_id"] for item in generated if item.get("added"))
    lines += ["", "## 加入 adapt 名单的用例",
              "只有嫌疑指令生成的用例在检出测试的时间窗内报错达到门槛，才会加入 adapt 名单。"
              f"这次写入名单的用例 {len(added)} 个" + ("：" + "、".join(added) if added else "") + "。"]
    (out_dir / "generation.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    detected = [{"test_id": item["test_id"], "fails": item["detection"].fails, "runs": item["detection"].runs,
                 "seconds": item["detection"].seconds, "verdict": item["detection"].verdict,
                 "detail": item["detection"].detail, "added_to_pool": bool(item.get("added"))}
                for item in generated if item.get("detection") is not None]
    (out_dir / "detection.json").write_text(json.dumps(detected, ensure_ascii=False, indent=2) + "\n",
                                            encoding="utf-8")
