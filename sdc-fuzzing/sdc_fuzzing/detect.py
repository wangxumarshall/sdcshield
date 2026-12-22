#!/usr/bin/env python3
"""检出测试：让一个用例在时间窗内运行，统计它报错的次数。

规则与离线检测脚本 scripts/run/sdc_detect.sh 相同：用例一报错，这次运行就结束，记 1 次报错，
然后立刻重新运行它。时间窗内累计的报错达到指定的次数，这个用例就算有效。
"""
from __future__ import annotations

import dataclasses
import os
import pathlib
import re
import signal
import subprocess
import tempfile
import time

DEFAULT_WINDOW_S = 300          # 时间窗：5 分钟
DEFAULT_MIN_FAILS = 3           # 时间窗内报错达到这个次数才算有效


@dataclasses.dataclass
class DetectResult:
    """一个用例的检出测试结果。verdict 取“有效”“未达标”“未完成”“未做”之一。"""

    test_id: str
    fails: int = 0               # 时间窗内报错的次数
    runs: int = 0                # 运行了几次
    seconds: int = 0             # 实际用时
    verdict: str = "未做"
    detail: str = ""


def classify_run(result_file, returncode: int) -> str:
    """判断一次运行的结果：fail（报错）、pass（没有报错）、skip（被跳过）、incomplete（没有留下完整的结果）。
    判断方法与 FARRON、离线检测脚本相同：看结果文件里的 result 行和最后一行 exit。"""
    try:
        text = pathlib.Path(result_file).read_text(encoding="utf-8", errors="replace")
    except OSError:
        text = ""
    lines = [line for line in text.splitlines() if not line.startswith("#")]
    if any(re.search(r"result: (fail|crash)", line) for line in lines):
        return "fail"
    if any(re.match(r"exit: (fail|crash)", line) for line in lines):
        return "fail"
    if any(re.search(r"result: skip", line) for line in lines):
        return "skip"
    if returncode == 0 and text.strip():
        return "pass"
    return "incomplete"


def _stop(proc) -> None:
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except OSError:
        pass
    try:
        proc.wait(timeout=30)
    except Exception:
        pass


def run_window(binary, test_id, window_s=DEFAULT_WINDOW_S, min_fails=DEFAULT_MIN_FAILS,
               out_dir=None, extra_args=()) -> DetectResult:
    """在全部处理器核上运行一个用例，最多运行 window_s 秒，统计报错的次数。
    每次运行的结果文件写在 out_dir 里。"""
    result = DetectResult(test_id=test_id)
    if out_dir is None:
        out_dir = tempfile.mkdtemp(prefix="sdc-fuzzing-detect-")
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    binary = str(binary)
    started = time.monotonic()
    while True:
        left = window_s - (time.monotonic() - started)
        if left < 1:
            break
        result.runs += 1
        result_file = out_dir / f"{test_id}.{result.runs}.yaml"
        # 上一次运行留下的同名结果文件要先删掉，否则这次运行没有写出结果时会被误读
        try:
            result_file.unlink()
        except OSError:
            pass
        argv = [binary, "--quality=-1", "-e", test_id, "-t", str(int(left) * 1000), "-Y",
                "-o", str(result_file), *extra_args]
        try:
            proc = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                    stderr=subprocess.DEVNULL, start_new_session=True)
        except OSError as exc:
            result.verdict, result.detail = "未完成", f"无法运行 sdcshield：{exc}"
            break
        try:
            returncode = proc.wait(timeout=left + 30)
        except subprocess.TimeoutExpired:
            _stop(proc)
            returncode = 124
        outcome = classify_run(result_file, returncode)
        if outcome == "fail":
            result.fails += 1
            if result.fails >= min_fails:
                break
        elif outcome == "pass":
            break                       # 这段时间里一直没有报错，不必再运行
        elif outcome == "skip":
            result.detail = "用例在这台机器上被跳过"
            break
        else:
            result.detail = "有一次运行没有留下完整的结果（可能被强行结束）"
            break
    result.seconds = int(time.monotonic() - started)
    if result.verdict == "未做":
        result.verdict = "有效" if result.fails >= min_fails else "未达标"
    return result
