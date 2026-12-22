#!/usr/bin/env python3
"""sdc-fuzzing：从内核 panic 信息自动生成 SDCShield 测试用例。

流水线：收集 -> 分析 -> 反汇编 -> 转写 -> 生成 -> 加压力 -> 验证。
只用 Python 标准库；规则固定，不依赖网络或大模型。
"""
from __future__ import annotations

import argparse
import datetime
import os
import pathlib
import sys
import time

if __package__ in (None, ""):
    # 被当作脚本直接运行时，把程序所在的文件夹加入搜索路径，再按包的方式导入
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from sdc_fuzzing import (analyze, census, collect, detect, entry, generate as generate_module,
                             kernel, lift, logfiles, pool, pressure, records, report, verify)
else:
    from . import (analyze, census, collect, detect, entry, generate as generate_module, kernel, lift,
                   logfiles, pool, pressure, records, report, verify)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="sdc-fuzzing",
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
    parser.add_argument("--out", metavar="DIR", help="报告输出目录（默认 <repo>/sdc_fuzzing_out/<时间戳>）")
    parser.add_argument("--stage", choices=("collect", "analyze", "generate", "all"), default="all",
                        help="运行到哪一步（默认 all）")
    parser.add_argument("--force", action="store_true",
                        help="记录分散在多个核时仍然继续生成")
    parser.add_argument("--stores", type=_bounded(1, 64), default=4, metavar="N",
                        help="压力模块 P1：连续写入次数，1 到 64（默认 4）")
    parser.add_argument("--addr-checks", type=_bounded(1, 64), default=4, metavar="N",
                        help="压力模块 P2：地址比对次数，1 到 64（默认 4）")
    parser.add_argument("--compare-interval", type=float, default=20.0, metavar="SECONDS",
                        help="压力模块 P3：黄金值比较间隔秒数（默认 20）")
    parser.add_argument("--no-verify", action="store_true", help="生成后不运行验证门")
    parser.add_argument("--no-detect", action="store_true",
                        help="通过验证后不做检出测试（默认做：每个用例在全部核上最多运行一个时间窗，统计报错次数）")
    parser.add_argument("--detect-min-fails", type=_bounded(1, 1000000), default=detect.DEFAULT_MIN_FAILS,
                        metavar="N", help="检出测试里，时间窗内报错多少次才算有效（默认 3）")
    parser.add_argument("--detect-window", type=_positive_seconds, default=detect.DEFAULT_WINDOW_S,
                        metavar="SECONDS", help="检出测试里每个用例的时间窗，单位秒（默认 300）")
    parser.add_argument("--no-add-to-pool", action="store_true",
                        help="检出测试里有效的用例不写入 farron/Testcase_Pool.md 的 adapt 系列名单")
    return parser


def default_out_dir(repo: pathlib.Path) -> pathlib.Path:
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    return repo / "sdc_fuzzing_out" / stamp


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
    denied_dirs = []
    sources = collect.discover(roots + files + explicit_inputs, unreadable=denied_dirs)
    for path in denied_dirs:
        warnings.append(f"目录没有权限进入，其中的文件没有读取: {path}")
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
    image_release = None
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
    # 记录里可能不止一个内核版本（日志跨了一次升级）：每个版本都要和 vmlinux 核对，
    # 版本不一致的记录逐条注明
    releases = sorted({rec.kernel_release for rec in recs if rec.kernel_release})
    mismatch_warnings = []
    for release in releases:
        if image_release and release != image_release:
            mismatch_warnings.append(f"有记录来自内核 {release}，与 vmlinux 的版本 {image_release} 不一致，"
                                    "这些记录的反汇编结果仅供参考")
    for rec, analysis in zip(recs, analyses):
        if rec.kernel_release and image_release and rec.kernel_release != image_release:
            analysis.notes.append(f"这条记录来自内核 {rec.kernel_release}，vmlinux 是 {image_release}，"
                                 "反汇编结果仅供参考")
    kinds = records.RecKind
    censuses = {
        "fault": census.census(recs),
        "survivable": census.census(recs, kinds=(kinds.SURVIVABLE,)),
        "fatal": census.census(recs, kinds=(kinds.OOPS,)),
        "other": census.census(recs, kinds=(kinds.OTHER_WARN,)),
    }
    return censuses, analyses, warnings + mismatch_warnings


def _positive_seconds(text: str) -> float:
    try:
        value = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError("应当是大于 0 的秒数")
    if not value > 0:
        raise argparse.ArgumentTypeError(f"应当是大于 0 的秒数（现在是 {text}）")
    return value


def _bounded(low: int, high: int):
    """命令行上取值范围有限的整数参数。--stores 取得过大时，压力模块 P1 的写入会超出比较缓冲区。"""
    def convert(text: str) -> int:
        try:
            value = int(text)
        except ValueError:
            raise argparse.ArgumentTypeError(f"应当是 {low} 到 {high} 之间的整数")
        if not low <= value <= high:
            raise argparse.ArgumentTypeError(f"应当是 {low} 到 {high} 之间的整数（现在是 {value}）")
        return value
    return convert


def _rebuild(repo: pathlib.Path) -> None:
    """生成目录的内容变了之后：重新配置并重新构建，让构建结果与磁盘上剩下的用例一致。"""
    _reconfigure(repo)
    if (repo / "builddir").is_dir():
        try:
            kernel.run_cmd(["ninja", "-C", str(repo / "builddir"), "-j", kernel.build_jobs()], timeout=7200)
        except kernel.ToolError:
            pass


def _reconfigure(repo: pathlib.Path) -> None:
    """生成目录的构建脚本变化后，按仓库惯例重新配置构建目录（先碰一下 short id 生成脚本）。"""
    build_dir = repo / "builddir"
    if not build_dir.is_dir():
        return
    short_ids = repo / "scripts" / "generate-short-ids.pl"
    if short_ids.exists():
        short_ids.touch()
    env = dict(os.environ)
    env.setdefault("PKG_CONFIG_PATH", str(repo / "third-party" / "eigen5"))
    # 在仓库目录里执行：有的 meson 版本在仓库之外的目录下重新配置会找不到源码目录
    kernel.run_cmd(["meson", "setup", "--reconfigure", str(build_dir)], timeout=1800, env=env, cwd=str(repo))


def run_generate(args, recs, analyses, detect_dir=None) -> tuple:
    """生成用例并逐个运行验证门，再做检出测试。返回 (生成的用例列表, 跳过的记录, 被删除的用例)。
    没有通过全部检查的用例会从生成目录删除。
    通过全部检查的用例接着做检出测试；检出测试里有效的用例写进 farron/Testcase_Pool.md 的 adapt 系列名单。
    每个用例的信息里：gates 是验证门的结果，kept 表示是否保留，detection 是检出测试的结果（没有做时为 None），
    added 表示这次是否新写进了名单。"""
    cfg = pressure.PressureConfig(args.stores, args.addr_checks, args.compare_interval)
    repo = pathlib.Path(args.repo)
    kinds = records.RecKind
    skipped, chosen = [], {}
    for number, analysis in enumerate(analyses, start=1):
        rec = analysis.record
        if rec.kind is kinds.SURVIVABLE:
            if analysis.family != "内核拷贝函数里的访存":
                skipped.append((number, "出错位置不在内核的拷贝路径里，只做分析"))
                continue
            if not analysis.trigger:
                skipped.append((number, "调用栈里没有可以重放的系统调用，无法制造入口"))
                continue
            spec = entry.spec_from_trigger(analysis, cfg)
            specs = [spec] if spec is not None else []
        elif rec.kind is kinds.OOPS:
            lifted = lift.lift_window(analysis)
            if lifted.status == "skip":
                skipped.append((number, lifted.reason))
                continue
            try:
                # 每个嫌疑指令序列生成两个版本：按内核原样的 8 字节读取，和把只作为数据读取的装载加宽为
                # 一次读 16 个字节。两个版本都带上已验证有效的用例里起作用的触发条件
                specs = [generate_module.spec_from_lift(analysis, lifted, cfg, recipe=True)]
                if generate_module.has_widenable_load(lifted):
                    specs.append(generate_module.spec_from_lift(analysis, lifted, cfg,
                                                                recipe=True, widen=True))
            except ValueError as exc:
                skipped.append((number, f"无法生成：{exc}"))
                continue
        else:
            continue                # 其他告警和无法识别的记录不生成用例
        if not specs:
            skipped.append((number, "无法生成用例"))
        for spec in specs:
            if spec.test_id in chosen:
                chosen[spec.test_id]["records"].append(number)
            else:
                chosen[spec.test_id] = {"spec": spec, "records": [number]}
    generated = list(chosen.values())
    failed = []
    if not generated:
        # 一个用例也没有生成：以前生成的旧文件同样要清掉，否则它们还留在构建里
        if generate_module.remove_stale(repo, []):
            _rebuild(repo)
        return generated, skipped, failed
    paths = generate_module.write_tests(repo, [item["spec"] for item in generated])
    _reconfigure(repo)
    # 写出的文件按用例名排序，与记录顺序不同：按用例名对应，不能按位置
    paths_by_id = {path.stem: path for path in paths}
    for item in generated:
        spec = item["spec"]
        path = paths_by_id[spec.test_id]
        item.update(test_id=spec.test_id, entry_kind=spec.entry_kind, detection=None, added=False)
        if args.no_verify:
            item.update(gates=[], kept=True)
            continue
        try:
            gates = verify.run_gates(repo, spec, evidence=spec.evidence or None)
        except kernel.ToolError as exc:
            gates = [verify.GateResult("V1", False, f"验证无法执行：{exc}")]
        item["gates"] = gates
        item["kept"] = all(gate.ok for gate in gates)
        if not item["kept"]:
            failed.append((spec.test_id, "；".join(f"{gate.gate}：{gate.detail}"
                                                   for gate in gates if not gate.ok)))
            continue
        # 通过了全部检查，再做检出测试：在全部核上运行一个时间窗，统计报错次数
        if not args.no_detect:
            item["detection"] = detect.run_window(repo / "builddir" / "sdcshield", spec.test_id,
                                                  window_s=args.detect_window,
                                                  min_fails=args.detect_min_fails, out_dir=detect_dir)
            found = item["detection"]
            print(f"检出测试 {spec.test_id}：{found.verdict}，时间窗内报错 {found.fails} 次，"
                  f"运行 {found.runs} 次，用时 {found.seconds} 秒")
    # 检出测试里有效的用例写进 adapt 系列名单
    detected = [item["detection"] for item in generated if item.get("detection") is not None]
    if any(found.verdict == "有效" for found in detected) and not args.no_add_to_pool:
        try:
            added = set(pool.add_proven(repo, detected, time.strftime("%Y-%m-%d")))
        except (OSError, ValueError) as exc:
            print(f"有效的用例没有写进 adapt 系列名单：{exc}")
        else:
            for item in generated:
                item["added"] = item["test_id"] in added
            if added:
                print(f"有 {len(added)} 个用例写进了 farron/Testcase_Pool.md 的 adapt 系列名单："
                      + "、".join(sorted(added)))
    removed = [item for item in generated if not item["kept"]]
    if removed:
        for item in removed:
            paths_by_id[item["test_id"]].unlink(missing_ok=True)
    # 以前生成、这次没有保留的旧文件也清掉，构建脚本按磁盘上实际剩下的文件重写
    stale = generate_module.remove_stale(repo, [item["test_id"] for item in generated if item["kept"]])
    if removed or stale:
        generate_module.write_tests(repo, [item["spec"] for item in generated if item["kept"]])
        _rebuild(repo)
    return generated, skipped, failed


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
    denied_dirs = [warning for warning in warnings if "没有权限进入" in warning]
    if denied_dirs:
        print(f"有 {len(denied_dirs)} 个目录没有权限进入，其中的文件没有收集。"
              "读全需要 root 权限，或先把这些目录复制到有权限的目录。")
    denied = [warning for warning in warnings if "没有权限" in warning and "没有权限进入" not in warning]
    if denied:
        print(f"有 {len(denied)} 个文件没有权限读取，其中的记录没有收集。"
              "读全需要 root 权限：用 sudo 运行本程序，或先把这些文件复制到有权限的目录，"
              "再用 --kdump-dir、--messages 指定。")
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
        fault = censuses["fault"]
        if fault.total and not fault.concentrated and not args.force:
            print("记录分散在多个核上，默认不生成用例（加 --force 可强制继续）")
            return 0
        generated, skipped, failed = run_generate(args, recs, analyses, detect_dir=out / "detect")
        report.write_generation(out, generated, skipped, failed)
        kept = sum(1 for item in generated if item["kept"])
        print(f"生成 {len(generated)} 个用例，保留 {kept} 个；跳过的记录 {len(skipped)} 条")
        if not args.no_verify and not args.no_detect:
            proven = sum(1 for item in generated
                         if item["detection"] is not None and item["detection"].verdict == "有效")
            print(f"检出测试：有效的用例 {proven} 个（时间窗 {args.detect_window:g} 秒内报错 "
                  f"{args.detect_min_fails} 次或更多才算有效）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
