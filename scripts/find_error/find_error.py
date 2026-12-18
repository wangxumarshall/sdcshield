#!/usr/bin/env python3
"""find_error：从内核 panic 信息自动生成 SDCShield 测试用例。

流水线：收集 -> 分析 -> 反汇编 -> 转写 -> 生成 -> 加压力 -> 验证。
只用 Python 标准库；规则固定，不依赖网络或大模型。
"""
import argparse
import pathlib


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


def main(argv=None) -> int:
    parser = build_parser()
    try:
        parser.parse_args(argv)
    except SystemExit as exc:
        code = exc.code
        return 0 if code in (None, 0) else 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
