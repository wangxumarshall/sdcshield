"""farron Testcase Pool：静态种子（Testcase_Pool.md：活跃级 39 / 基础级 20）+ 运行时可疑级标记。
可疑级 = 某测试用例在某核上产生过新错误（定期测试发现 → 针对当前核心标记，规格 2.(3)）。
运行时标记持久化 state.json（逐次 fsync）。
"""
import json
import os
import re

LEVELS = ("可疑级", "活跃级", "基础级")


class Pool:
    def __init__(self, md_path: str, state_path: str):
        self.md_path = md_path
        self.state_path = state_path
        self.active = []          # 活跃级（静态种子，39 项）
        self.basic = []           # 基础级（静态种子，20 项）
        self.suspicious = {}      # 可疑级（运行时）：core(str) -> [test, ...]
        self.load_static()
        self.load_state()

    # ---- 静态种子 ----
    def load_static(self):
        with open(self.md_path, encoding="utf-8") as handle:
            text = handle.read()
        m = re.search(r"## 附：Testcase Pool 机器可读名单.*?```\w*\n(.*?)```", text, re.S)
        if m is None:
            raise ValueError(f"用例名单 {self.md_path} 里没有找到「附：Testcase Pool 机器可读名单」一节（其中应当有一个代码块，每行一个用例名）")
        self.active = [l.strip() for l in m.group(1).splitlines() if l.strip()]
        # 基础级一节到下一个二级标题为止；它已经是文件最后一节时到文件末尾为止
        sec = re.search(r"## 二、基础级(.*?)(?=\n## |\Z)", text, re.S)
        self.basic = re.findall(r"`([a-z0-9_]+)`", sec.group(1)) if sec else []

    # ---- 运行时可疑级 ----
    def mark_suspicious(self, core: int, test: str) -> bool:
        lst = self.suspicious.setdefault(str(core), [])
        if test in lst:
            return False
        lst.append(test)
        self.save_state()
        return True

    # ---- 调度查询 ----
    def priority_tests(self):
        """定期测试优先队列：可疑级（针对各自核心）> 活跃级 > 基础级。"""
        susp = [("可疑级", c, t) for c, ts in self.suspicious.items() for t in ts]
        return (susp
                + [("活跃级", "*", t) for t in self.active]
                + [("基础级", "*", t) for t in self.basic])

    def deep_tests_for_core(self, core: int):
        """可疑状态深度测试：该核的可疑级 + 活跃级（规格 3.(2)）。"""
        return ([("可疑级", t) for t in self.suspicious.get(str(core), [])]
                + [("活跃级", t) for t in self.active])

    # ---- 持久化 ----
    def save_state(self):
        os.makedirs(os.path.dirname(self.state_path), exist_ok=True)
        with open(self.state_path, "w") as f:
            json.dump({"suspicious": self.suspicious}, f, ensure_ascii=False)
            f.flush()
            os.fsync(f.fileno())

    def load_state(self):
        if os.path.exists(self.state_path):
            self.suspicious = json.load(open(self.state_path)).get("suspicious", {})
