#!/usr/bin/env python3
"""find_error：从内核 panic 信息自动生成 SDCShield 测试用例。

流水线：收集 -> 分析 -> 反汇编 -> 转写 -> 生成 -> 加压力 -> 验证。
只用 Python 标准库；规则固定，不依赖网络或大模型。
"""
from __future__ import annotations

import argparse
import datetime
import pathlib
import sys

if __package__ in (None, ""):
    # 被当作脚本直接运行时（python3 scripts/find_error/find_error.py），把仓库根目录加入搜索路径，
    # 再按包的方式导入，这样包内其余模块的相对导入才能成立
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]))
    from scripts.find_error import analyze, census, collect, kernel, logfiles, records, report
else:
    from . import analyze, census, collect, kernel, logfiles, records, report


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="find_error",
        description="从鲲鹏 920 的内核 panic 信息生成 SDCShield 测试用例",
    )
    parser.add_argument("--kdump-dir", action="append", default=[], metavar="DIR",
                        help="kdump 转储目录，可重复；不给时自动查找")
    parser.add_argument("--messages", action="append", default=[], metavar="PATH",
                        help="内核日志文件（如 /var/log/messages），可重复；不给时自动查找")
    parser.add_argument("--input", action="append", default=[], metavar="PATH",
                        help="任意日志文件，可重复")
    parser.add_argument("--vmlinux", metavar="PATH", help="崩溃内核的 vmlinux；不给时自动查找")
    parser.add_argument("--repo", default=".", metavar="PATH",
                        help="SDCShield 仓库根目录（默认当前目录）")
    parser.add_argument("--out", metavar="DIR", help="报告输出目录（默认 <repo>/find_error_out/<时间戳>）")
    parser.add_argument("--stage", choices=("collect", "analyze", "generate", "all"), default="all",
                        help="运行到哪一步（默认 all）")
    parser.add_argument("--force", action="store_true",
                        help="记录分散在多个核时仍然继续生成")
    parser.add_argument("--stores", type=int, default=4, metavar="N",
                        help="压力模块 P1：连续写入次数（默认 4）")
    parser.add_argument("--addr-checks", type=int, default=4, metavar="N",
                        help="压力模块 P2：地址比对次数（默认 4）")
    parser.add_argument("--compare-interval", type=float, default=20.0, metavar="SECONDS",
                        help="压力模块 P3：黄金值比较间隔秒数（默认 20）")
    parser.add_argument("--no-verify", action="store_true", help="生成后不运行验证门")
    return parser


def default_out_dir(repo: pathlib.Path) -> pathlib.Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    return repo / "find_error_out" / stamp


def run_collect(args) -> tuple:
    """收集：找出日志文件、读入、切块、去重。返回 (记录列表, 警告列表)。"""
    warnings = []
    explicit_inputs = [pathlib.Path(path) for path in args.input]
    for path in explicit_inputs:
        if not path.is_file() and not path.is_dir():
            warnings.append(f"读取失败：文件不存在: {path}")
    roots = [pathlib.Path(path) for path in args.kdump_dir]
    if not args.kdump_dir:
        try:
            conf = pathlib.Path("/etc/kdump.conf").read_text(encoding="utf-8")
        except OSError:
            conf = None
        roots += collect.kdump_dir(conf) or [pathlib.Path("/var/crash")]
    files = [pathlib.Path(path) for path in args.messages]
    if not args.messages:
        files.append(pathlib.Path("/var/log"))
    sources = collect.discover(roots + files + explicit_inputs)
    recs = []
    for source in sources:
        try:
            text = logfiles.read_text(source.path)
        except logfiles.FindErrorError as exc:
            warnings.append(f"读取失败：{exc}")
            continue
        try:
            recs.extend(records.parse(text, source.path))
        except Exception as exc:                     # 单个文件解析出错不影响其余文件
            warnings.append(f"解析失败：{source.path}: {exc.__class__.__name__}: {exc}")
    return records.dedup(recs), warnings


def run_analyze(args, recs) -> tuple:
    """分析：普查并逐条分析。返回 (各类普查结果, 分析结果列表, 警告列表)。"""
    warnings = []
    release = next((rec.kernel_release for rec in recs if rec.kernel_release), None)
    vmlinux = pathlib.Path(args.vmlinux) if args.vmlinux else kernel.find_vmlinux(release)
    kern = None
    if vmlinux is None:
        if recs:
            warnings.append(f"没有找到内核 {release or ''} 的 vmlinux，只能做不依赖反汇编的分析")
    elif not vmlinux.is_file():
        warnings.append(f"vmlinux 不存在: {vmlinux}，只能做不依赖反汇编的分析")
    else:
        try:
            kern = kernel.KernelImage(vmlinux)
            image_release = kern.release()
            if image_release and release and image_release != release:
                warnings.append(f"vmlinux 的内核版本 {image_release} 与记录里的 {release} 不一致，"
                                "反汇编结果仅供参考")
        except kernel.ToolError as exc:
            warnings.append(f"无法使用 vmlinux：{exc}")
            kern = None
    analyses = []
    for rec in recs:
        try:
            analyses.append(analyze.analyze_record(rec, kern))
        except kernel.ToolError as exc:
            analyses.append(analyze.Analysis(record=rec, notes=[f"工具错误：{exc}"]))
    kinds = records.RecKind
    censuses = {
        "fault": census.census(recs),
        "survivable": census.census(recs, kinds=(kinds.SURVIVABLE,)),
        "fatal": census.census(recs, kinds=(kinds.OOPS,)),
        "other": census.census(recs, kinds=(kinds.OTHER_WARN,)),
    }
    return censuses, analyses, warnings


def _print_census(censuses) -> None:
    for key, label in (("survivable", "可幸存记录"), ("fatal", "致命记录"), ("other", "其他告警")):
        result = censuses[key]
        print(f"{label}：{result.total} 条" + (f"，CPU {result.top_cpu} 占 {result.top_ratio:.0%}"
                                             if result.total else ""))
    fault = censuses["fault"]
    if fault.total and not fault.concentrated:
        print("记录分散在多个核上，默认不继续生成用例（加 --force 可强制继续）")


def main(argv=None) -> int:
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        code = exc.code
        return 0 if code in (None, 0) else 2
    repo = pathlib.Path(args.repo)
    recs, warnings = run_collect(args)
    print(f"收集到 {len(recs)} 条记录")
    if args.stage == "collect":
        for warning in warnings:
            print(warning)
        return 0
    censuses, analyses, analyze_warnings = run_analyze(args, recs)
    _print_census(censuses)
    out = pathlib.Path(args.out) if args.out else default_out_dir(repo)
    report.write_analysis(out, recs, censuses, analyses, warnings + analyze_warnings)
    for warning in analyze_warnings:
        print(warning)
    print(f"分析报告：{out}")
    if args.stage in ("generate", "all"):
        print("生成阶段尚未实现")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
