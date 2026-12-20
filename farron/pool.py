"""farron 用例池：活跃级（按指令类分级）、adapt 系列、基础级，加上运行时的可疑级和生成级。

活跃级来自 Testcase_Pool.md，每个用例标明它使用的指令类：
  sve2     需要 SVE2
  sve      需要 SVE（第一代 SVE 即可）
  neon     使用 NEON
  nonsimd  不使用 SIMD 指令
sve2 与 sve 同属 SVE 指令类。

巡逻顺序（用户 2026-12-20 规则）：
  1. 先看机器支持哪种指令集：有 SVE2 先用 sve2 类，否则有 SVE 先用 sve 类，否则先用 neon 类；
     NEON 类都没有检出，再用 nonsimd 类。
  2. 活跃级都没有检出，用 adapt 系列的全部用例。
  3. 还没有检出，用基础级。
  4. 都没有检出，用 sdc-fuzzing 针对这台机器生成的用例（生成级）。
每一轮巡逻按这个顺序把所有用例各运行一次。

可疑级 = 某个用例曾在某个核上报错（定期测试发现后针对这个核标记）。可疑级始终排在最前面。
运行时标记持久化到 state.json（逐次 fsync）。
"""
import json
import os
import re

CLASSES = ("sve2", "sve", "neon", "nonsimd")
SVE_CLASSES = ("sve2", "sve")


def detect_isa():
    """机器支持的指令集：{"sve2": bool, "sve": bool, "neon": bool}。
    先读内核给出的硬件能力位；Python 里没有这个函数时（Python 3.7 之前），改读 /proc/cpuinfo 的 Features 一行。"""
    hwcap = hwcap2 = 0
    if hasattr(os, "getauxval"):
        try:
            hwcap = os.getauxval(16)        # AT_HWCAP
            hwcap2 = os.getauxval(26)       # AT_HWCAP2
        except (OSError, ValueError):
            hwcap = hwcap2 = 0
    if hwcap or hwcap2:
        return {"sve2": bool(hwcap2 & (1 << 1)),       # HWCAP2_SVE2
                "sve": bool(hwcap & (1 << 22)),        # HWCAP_SVE
                "neon": bool(hwcap & (1 << 1))}        # HWCAP_ASIMD
    features = set()
    try:
        with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                if line.startswith("Features"):
                    features = set(line.split(":", 1)[1].split())
                    break
    except OSError:
        pass
    return {"sve2": "sve2" in features, "sve": "sve" in features, "neon": "asimd" in features}


def class_order(isa):
    """这台机器上活跃级各类的使用顺序。"""
    order = []
    if isa.get("sve2"):
        order.append("sve2")
    if isa.get("sve"):
        order.append("sve")
    if isa.get("neon"):
        order.append("neon")
    order.append("nonsimd")
    return order


class Pool:
    def __init__(self, md_path: str, state_path: str):
        self.md_path = md_path
        self.state_path = state_path
        self.active = []          # 活跃级：[(用例名, 指令类)]
        self.adapt = []           # adapt 系列：[用例名]
        self.basic = []           # 基础级：[用例名]
        self.generated = []       # 生成级：[用例名]（sdc-fuzzing 为这台机器生成的）
        self.suspicious = {}      # 可疑级（运行时）：core(str) -> [test, ...]
        self.load_static()
        self.load_state()

    # ---- 静态种子 ----
    def load_static(self):
        with open(self.md_path, encoding="utf-8") as handle:
            text = handle.read()
        self.active = self._block(text, "## 附一：活跃级", two_fields=True)
        if not self.active:
            raise ValueError(f"用例名单 {self.md_path} 的「附一：活跃级」一节里没有用例"
                             f"（代码块中每行应是“用例名 指令类”）")
        self.adapt = self._block(text, "## 附二：adapt 系列", two_fields=False)
        sec = re.search(r"## 二、基础级(.*?)(?=\n## |\Z)", text, re.S)
        self.basic = re.findall(r"`([a-z0-9_]+)`", sec.group(1)) if sec else []

    @staticmethod
    def _block(text, heading, two_fields):
        """取出某个标题之后第一个代码块里的内容。two_fields 为真时每行是“用例名 指令类”。"""
        match = re.search(re.escape(heading) + r".*?```[a-z]*\n(.*?)```", text, re.S)
        if match is None:
            return []
        items = []
        for line in match.group(1).splitlines():
            parts = line.split()
            if not parts:
                continue
            if two_fields:
                if len(parts) != 2 or parts[1] not in CLASSES:
                    raise ValueError(f"用例名单里这一行无法识别（应为“用例名 指令类”，指令类取 "
                                     f"{'/'.join(CLASSES)}）：{line.strip()}")
                items.append((parts[0], parts[1]))
            else:
                items.append(parts[0])
        return items

    def active_in_order(self, isa):
        """活跃级用例按这台机器的使用顺序排列：[(用例名, 指令类)]。"""
        return [(test, cls) for cls in class_order(isa) for test, c in self.active if c == cls]

    # ---- 运行时可疑级 ----
    def mark_suspicious(self, core: int, test: str) -> bool:
        lst = self.suspicious.setdefault(str(core), [])
        if test in lst:
            return False
        lst.append(test)
        self.save_state()
        return True

    def suspicious_items(self):
        return [("可疑级", int(core), test) for core, tests in self.suspicious.items() for test in tests]

    # ---- 一轮巡逻的计划 ----
    def round_plan(self, isa):
        """一轮巡逻里依次运行的用例：(级别, 核, 用例)。核为 "*" 表示可靠池里的全部核。"""
        plan = [("活跃级(" + cls + ")", "*", test) for test, cls in self.active_in_order(isa)]
        plan += [("adapt 系列", "*", test) for test in self.adapt]
        plan += [("基础级", "*", test) for test in self.basic]
        plan += [("生成级", "*", test) for test in self.generated]
        return plan

    def deep_tests_for_core(self, core: int, isa):
        """可疑状态的深度测试：该核的可疑级用例，然后是活跃级用例（按这台机器的使用顺序）。"""
        return ([("可疑级", t) for t in self.suspicious.get(str(core), [])]
                + [("活跃级(" + cls + ")", t) for t, cls in self.active_in_order(isa)])

    # ---- 生成级 ----
    def refresh_generated(self, available):
        """sdc-fuzzing 生成的用例名都以 sdc_fuzzing_ 开头。available 是 sdcshield 当前登记的全部用例名。"""
        self.generated = sorted(t for t in (available or ()) if t.startswith("sdc_fuzzing_"))

    # ---- 持久化 ----
    def save_state(self):
        os.makedirs(os.path.dirname(self.state_path) or ".", exist_ok=True)
        with open(self.state_path, "w") as f:
            json.dump({"suspicious": self.suspicious}, f, ensure_ascii=False)
            f.flush()
            os.fsync(f.fileno())

    def load_state(self):
        if os.path.exists(self.state_path):
            with open(self.state_path, encoding="utf-8") as handle:
                self.suspicious = json.load(handle).get("suspicious", {})
