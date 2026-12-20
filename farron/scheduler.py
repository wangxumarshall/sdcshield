"""farron 调度器 + sdcshield 引擎封装。
检出规则（战役 v2 演化，墙收教训内建）：
  yaml `level: error` / `result: fail|crash` / `exit: fail|crash` / console `E> ` 任一命中 = 检出；
  rc 仅作元数据——无信号的 rc=124/137（收尾超时墙收，mrn_reloaded 教训）不算检出。
时长分配（规格 2-1"根据温度边界动态分配测试时长"）：
  duration = base_ms × clamp(tail / boundary, 0.5, 2.0)——越接近边界暴露越充分。
"""
import os
import re
import signal
import subprocess
import time
from dataclasses import dataclass, field

from tempctl import TempDecision


@dataclass
class TestResult:
    test: str
    cores: str
    detected: bool
    rc: int
    failed_cores: list = field(default_factory=list)
    yaml_path: str = ""


_YAML_ERR = re.compile(r"result: (fail|crash)|level: error|^exit: (fail|crash)", re.M)


class TestEngine:
    """sdcshield 封装：launch 后台起跑；poll 轮询（在跑返回 None）；kill 杀进程组（降载）。"""

    # 发现报错信号之后，给 sdcshield 多少秒时间自己跑完。报错发生在哪个核上，要等它收尾时才写进结果文件；
    # 一看到信号就结束进程，结果文件里就没有这部分内容，也就无法知道该隔离哪个核（0104 实测：连续检出 9 次，
    # 报错的核每次都是空列表）。sdcshield 在报错后会重试几次再结束，所以这段时间也是有限的
    GRACE_SECONDS = 120

    def __init__(self, bin_path, out_dir, grace_seconds=None):
        self.grace_seconds = self.GRACE_SECONDS if grace_seconds is None else grace_seconds
        self.bin = bin_path
        self.out_dir = out_dir
        os.makedirs(out_dir, exist_ok=True)
        self.proc = None
        self.cur = None
        self.seq = 0
        self._console_f = None

    @property
    def busy(self):
        return self.proc is not None

    @staticmethod
    def line_has_error(line: str) -> bool:
        return bool(_YAML_ERR.search(line)) or "E> " in line

    def launch(self, test, cpuset, duration_ms, tag="t"):
        self.seq += 1
        yaml_p = os.path.join(self.out_dir, f"{tag}_{self.seq:04d}.yaml")
        cons_p = os.path.join(self.out_dir, f"{tag}_{self.seq:04d}.console")
        # 不再套一层 timeout 命令：它按“测试时长加 15 秒”限时，而报错后的重试需要更久，
        # 进程被它结束时报错发生在哪个核上还没有写进结果文件（0104 实测）。时限由 poll 掌握
        # --quality=-1：名单里有 BETA 级别的用例（0203 系列、sdc-fuzzing 生成的用例都是），
        # 不加这个参数时 sdcshield 会把它们当作通过而不运行
        argv = [self.bin, "--quality=-1", "--cpuset=" + cpuset, "-e", test, "-t", str(duration_ms), "-o", yaml_p]
        self._console_f = open(cons_p, "w")
        self.proc = subprocess.Popen(argv, stdout=self._console_f,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.started = time.time()
        self.signal_at = None
        self.limit_s = duration_ms / 1000 + 15      # 没有报错信号时，最多运行这么久
        self.cur = {"test": test, "cores": cpuset, "yaml": yaml_p, "console": cons_p}

    def _signal(self) -> bool:
        if self.cur is None:
            return False
        for p in (self.cur["yaml"], self.cur["console"]):
            if os.path.exists(p):
                try:
                    with open(p, errors="replace") as f:
                        for line in f:
                            if self.line_has_error(line):
                                return True
                except OSError:
                    pass
        return False

    def poll(self):
        """在跑且无需处理 → None；结束、超时或已有报错信号且等到了结果 → TestResult 并清位。"""
        if self.proc is None:
            return None
        sig = self._signal()
        now = time.time()
        if sig and self.signal_at is None:
            self.signal_at = now
        rc = self.proc.poll()
        if rc is None:
            if sig:
                if now - self.signal_at < self.grace_seconds:
                    return None                 # 有报错信号：等它自己结束，拿到完整的结果文件
            elif now - self.started < self.limit_s:
                return None                     # 还在正常运行
            # 超过限定的时间仍在运行：结束它
            self.kill()
            try:
                self.proc.wait(timeout=10)
            except Exception:
                pass
            rc = self.proc.returncode
            if not sig:
                r = TestResult(self.cur["test"], self.cur["cores"], False, rc or 0, [], self.cur["yaml"])
                self._close()
                return r
        failed = self.parse_failed_cores(self.cur["yaml"])
        r = TestResult(self.cur["test"], self.cur["cores"], sig, rc or 0, failed, self.cur["yaml"])
        self._close()
        return r

    def kill(self):
        if self.proc is None:
            return
        try:
            os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
        except Exception:
            pass
        time.sleep(1.0)
        if self.proc.poll() is None:
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
            except Exception:
                pass

    def _close(self):
        try:
            if self._console_f:
                self._console_f.close()
        except Exception:
            pass
        self.proc = None
        self.cur = None
        self._console_f = None

    # 报错的线程记录：线程序号后面跟着它的处理器编号，再后面是 state: failed。
    # 处理器编号取 id 里的 logical 一项；线程序号只是这个核在 --cpuset 里的位置，可靠池不是从 0 号核
    # 连续排列时两者不相等（实测：--cpuset=5,6,7,8 时报错的是 thread 0，logical 是 5）
    # （编号一栏按宽度对齐，冒号后面的空格数不固定：127 个核时写成 logical:   0）
    _FAILED_THREAD = re.compile(
        r"- thread: (\S+)\s*\n\s+id: \{[^\n]*?logical:\s*(\d+)[^\n]*\}\s*\n\s+state: failed")
    _FAILED_THREAD_NO_ID = re.compile(r"- thread: (\d+)\s*\n\s+state: failed")

    @classmethod
    def parse_failed_cores(cls, yaml_path):
        """从结果文件的线程记录里找出报错的处理器编号（去重，按出现的先后）。
        记录里没有处理器编号时退回使用线程序号。"""
        if not (yaml_path and os.path.exists(yaml_path)):
            return []
        with open(yaml_path, errors="replace") as handle:
            text = handle.read()
        found = [int(logical) for _, logical in cls._FAILED_THREAD.findall(text)]
        if not found:
            found = [int(thread) for thread in cls._FAILED_THREAD_NO_ID.findall(text)]
        return list(dict.fromkeys(found))


class Scheduler:
    def __init__(self, base_ms=300000, deep_ms=600000, min_factor=0.5, max_factor=2.0):
        self.base_ms = base_ms
        self.deep_ms = deep_ms
        self.min_factor = min_factor
        self.max_factor = max_factor

    def duration_ms(self, d: TempDecision) -> int:
        if d.boundary <= 0:
            return self.base_ms
        f = min(self.max_factor, max(self.min_factor, d.tail / d.boundary))
        return int(self.base_ms * f)
