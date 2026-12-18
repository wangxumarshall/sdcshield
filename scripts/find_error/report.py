#!/usr/bin/env python3
"""报告：逐条记录的分析表、整机普查、结构化汇总。"""
from __future__ import annotations

import json
import pathlib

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
    cells = [str(number), rec.source.name, label, cpu, process, _site(rec, analysis),
             form, read_write, suspect, family, "—"]
    return "| " + " | ".join(cell.replace("|", "\\|") for cell in cells) + " |"


def _analysis_markdown(recs, analyses) -> str:
    by_id = {id(analysis.record): analysis for analysis in analyses}
    lines = ["# 逐条记录的分析", "", ANALYSIS_HEADER,
             "|---|---|---|---|---|---|---|---|---|---|---|"]
    for number, rec in enumerate(recs, start=1):
        analysis = by_id.get(id(rec))
        lines.append(_row(number, rec, analysis))
        if analysis is not None:
            for note in analysis.notes:
                lines.append(f"    - 备注（第 {number} 条）：{note}")
        for rank, suspect in enumerate(analysis.suspects, start=1) if analysis else []:
            lines.append(f"    - 嫌疑 {rank}（第 {number} 条）：{suspect.reason}")
    return "\n".join(lines) + "\n"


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
    unknown = [f"{rec.source.name}:{rec.line_no}" for rec in recs if rec.kind is records.RecKind.UNKNOWN]
    lines += ["", f"无法识别的记录 {len(unknown)} 条" + ("：" + "，".join(unknown) if unknown else "")]
    incomplete = [f"{rec.source.name}:{rec.line_no}" for rec in recs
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
                "source": rec.source.name, "line": rec.line_no, "kind": KIND_LABELS[rec.kind],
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


GENERATION_HEADER = "| 用例名 | 类型 | 来源记录序号 | 编译 V1 | 注册 V2 | 运行 V3 | 注错一 V4 | 注错二 V5 | 指令核对 V6 | 还原 V7 | 结论 |"


def write_generation(out_dir: pathlib.Path, generated: list, skipped: list, failed: list) -> None:
    """写 generation.md：每个用例一行，列出各项检查的结果；另列跳过的记录和被删除的用例。"""
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    lines = ["# 用例生成结果", "", GENERATION_HEADER,
             "|---|---|---|---|---|---|---|---|---|---|---|"]
    for item in generated:
        gates = {result.gate: result for result in item.get("gates", [])}

        def cell(name: str) -> str:
            result = gates.get(name)
            if result is None:
                return "未运行"
            return "通过" if result.ok else "失败"

        kind = "钉住指令" if item.get("entry_kind") == "pinned" else "制造入口"
        lines.append("| " + " | ".join([
            item.get("test_id", ""), kind, "，".join(str(number) for number in item.get("records", [])) or "—",
            *(cell(name) for name in ("V1", "V2", "V3", "V4", "V5", "V6", "V7")),
            "保留" if item.get("kept") else "删除",
        ]) + " |")
        for result in item.get("gates", []):
            if not result.ok:
                lines.append(f"    - {result.gate}：{result.detail}")
    lines += ["", f"被删除的用例 {len(failed)} 个"
              + ("：" + "；".join(f"{test_id}（{reason}）" for test_id, reason in failed) if failed else "")]
    lines += ["", f"跳过的记录 {len(skipped)} 条"]
    lines += [f"- 第 {number} 条：{reason}" for number, reason in skipped]
    (out_dir / "generation.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
