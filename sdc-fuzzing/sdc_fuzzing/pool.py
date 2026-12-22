#!/usr/bin/env python3
"""把检出测试里证明有效的生成用例写进 farron/Testcase_Pool.md 的 adapt 系列名单。

只有嫌疑指令生成的用例在检出测试的时间窗内报错达到门槛，才会写进名单；没有达到的用例只留在报告里。
"""
from __future__ import annotations

import pathlib
import re

POOL_PATH = pathlib.Path("farron") / "Testcase_Pool.md"
ADAPT_HEADING = "## 附二：adapt 系列"
RECORD_HEADING = "## 附四：sdc-fuzzing 自动加入的用例"
RECORD_INTRO = ("只有嫌疑指令生成的用例在检出测试的时间窗内报错达到门槛，才会加入上面的 adapt 系列名单；"
                "没有达到的用例只留在 sdc-fuzzing 的报告里。")
RECORD_HEADER = ("| 用例名 | 加入日期 | 时间窗内报错次数 | 运行次数 | 用时（秒） |\n"
                 "|---|---|---|---|---|")


def _adapt_block(text: str):
    """adapt 系列名单的代码块：返回 re.Match，第 1 组是代码块里的内容。"""
    return re.search(re.escape(ADAPT_HEADING) + r".*?```[a-z]*\n(.*?)```", text, re.S)


def add_proven(repo_root, results, date_text) -> list:
    """把结论为“有效”的用例写进 adapt 系列名单，并在文末的记录表里记下实测的报错次数。
    已经在名单里的用例不重复写入。返回这次新写入名单的用例名（按顺序）。"""
    path = pathlib.Path(repo_root) / POOL_PATH
    text = path.read_text(encoding="utf-8")
    block = _adapt_block(text)
    if block is None:
        raise ValueError(f"{path} 里找不到“{ADAPT_HEADING}”下面的名单代码块")
    names = block.group(1).split()
    added = []
    for result in results:
        if result.verdict == "有效" and result.test_id not in names:
            names.append(result.test_id)
            added.append(result.test_id)
    if not any(result.verdict == "有效" for result in results):
        return []                     # 没有有效的用例：名单和记录都不改动
    text = text[:block.start(1)] + "".join(name + "\n" for name in names) + text[block.end(1):]
    text = _record_rows(text, results, date_text)
    path.write_text(text, encoding="utf-8")
    return added


def _record_rows(text: str, results, date_text) -> str:
    """维护文末的记录表：每个有效的用例一行，重复运行时更新这一行。"""
    rows = {}
    if RECORD_HEADING in text:
        head, tail = text.split(RECORD_HEADING, 1)
        for line in tail.splitlines():
            match = re.match(r"\| `([a-z0-9_]+)` \| ([^|]+) \| (\d+) \| (\d+) \| (\d+) \|", line)
            if match:
                rows[match.group(1)] = tuple(part.strip() for part in match.groups())
    else:
        head = text.rstrip("\n") + "\n\n"
    for result in results:
        if result.verdict == "有效":
            rows[result.test_id] = (result.test_id, date_text, str(result.fails),
                                    str(result.runs), str(result.seconds))
    body = [RECORD_HEADING, "", RECORD_INTRO, "", RECORD_HEADER]
    body += [f"| `{name}` | {date} | {fails} | {runs} | {seconds} |"
             for name, date, fails, runs, seconds in rows.values()]
    return head + "\n".join(body) + "\n"
