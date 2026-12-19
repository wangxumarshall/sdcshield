"""farron 核心状态机：可靠池 / 可疑 / 缺陷 / 屏蔽 + 健康分析。
规格（用户 2026-10-25）3.(3)：缺陷核心数 < 2 → 仅屏蔽缺陷核心，其余核心返回可靠资源池；
否则整颗处理器退役。
解释（README 注明）：初始化时已知故障核（如本机 122）直接屏蔽并计入缺陷核心数（保守解释）。
"""
import enum
import json
import os


class Health(enum.Enum):
    RELIABLE = "reliable"
    SUSPICIOUS = "suspicious"
    DEFECTIVE = "defective"
    MASKED = "masked"


class Verdict(enum.Enum):
    NONE = "none"
    MASK_CORES = "mask_cores"          # 仅屏蔽缺陷核，其余回池
    RETIRE_PROCESSOR = "retire_processor"  # 整颗处理器退役


class CoreStateManager:
    def __init__(self, total_cores: int, known_faulty=set(), state_path=""):
        self.state_path = state_path
        self.total_cores = total_cores
        self.status = {c: Health.RELIABLE for c in range(total_cores)}
        self.defective = set()
        for c in known_faulty:
            self.status[c] = Health.MASKED
            self.defective.add(c)
        self.load_state()

    def reliable_pool(self):
        return sorted(c for c, s in self.status.items() if s == Health.RELIABLE)

    def flag_suspicious(self, core: int):
        if self.status.get(core) == Health.RELIABLE:
            self.status[core] = Health.SUSPICIOUS
            self.save_state()

    def confirm_defective(self, core: int):
        self.status[core] = Health.DEFECTIVE
        self.defective.add(core)
        self.save_state()

    def clear_suspicious(self, core: int):
        if self.status.get(core) == Health.SUSPICIOUS:
            self.status[core] = Health.RELIABLE
            self.save_state()

    def health_analysis(self) -> Verdict:
        """规格 3.(3)。仅在确诊新缺陷后调用（深度测试裁决点）。"""
        if not self.defective:
            return Verdict.NONE
        if len(self.defective) < 2:
            for c in self.defective:
                self.status[c] = Health.MASKED
            self.save_state()
            return Verdict.MASK_CORES
        return Verdict.RETIRE_PROCESSOR

    def export_pool(self, path: str):
        pool = self.reliable_pool()
        os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
        with open(path, "w") as f:
            f.write(" ".join(str(c) for c in pool) + "\n")
            f.flush()
            os.fsync(f.fileno())

    def save_state(self):
        if not self.state_path:
            return
        os.makedirs(os.path.dirname(self.state_path) or ".", exist_ok=True)
        data = {"status": {str(c): s.value for c, s in self.status.items()},
                "defective": sorted(self.defective)}
        with open(self.state_path, "w") as f:
            json.dump(data, f)
            f.flush()
            os.fsync(f.fileno())

    def load_state(self):
        if self.state_path and os.path.exists(self.state_path):
            d = json.load(open(self.state_path))
            self.status = {int(c): Health(v) for c, v in d["status"].items()}
            self.defective = set(d["defective"])
