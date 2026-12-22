#!/usr/bin/env python3
"""farron 运行时 SDC 守护（2026-10-25 规格）。

在线状态：(1) 用户应用只运行在可靠资源池核心上（导出 state/reliable_pool.txt）；
(2-1) 定期测试按优先级 可疑级>活跃级>基础级，时长随温度边界动态分配；
(2-2) 滑动窗口自适应温度边界，最新温度超界 → 降载（暂停测试负载 + 写 derating.flag 供应用侧联动）；
(3) 定期测试发现新错误 → 该测试针对该核标记可疑级并更新池。

可疑状态：(1) 定期测试/应用运行（report-error 钩子）异常触发；(2) 取该核可疑级+活跃级做深度测试；
(3) 健康分析：缺陷核心数<2 → 仅屏蔽缺陷核其余回池；≥2 → 整颗处理器退役。

用法：
  python3 farron.py run [--dry-run] [--conf farron/farron.conf]
  python3 farron.py status
  python3 farron.py report-error --core N
  python3 farron.py demo
"""
import argparse
import configparser
import json
import os
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tempctl import TempController
from pool import Pool, class_order, detect_isa
from corestate import Health, Verdict, CoreStateManager
from scheduler import Scheduler, TestEngine, TestResult
import logscan

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(HERE)          # sdcshield 仓库根目录


def resolve_binary(conf):
    """sdcshield 程序的位置：配置里写绝对路径或相对仓库根目录的路径，默认是 <仓库根>/builddir/sdcshield。
    以前它相对当前工作目录，而用例名单相对 farron/ 目录，两者对工作目录的假设相反，换一个目录启动就找不到程序。"""
    path = conf.get("farron", "sdcshield", fallback="builddir/sdcshield")
    return path if os.path.isabs(path) else os.path.join(REPO_ROOT, path)


def available_tests(binary):
    """sdcshield 当前登记的全部用例名（含 BETA 和 SKIP 级）；程序不存在或无法运行时返回 None。"""
    try:
        out = subprocess.run([binary, "--quality=-1", "--list-tests"],
                             capture_output=True, text=True, timeout=120).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    return set(out.split())


class FakeEngine:
    """测试/演示引擎：script 队列依次返回 (detected, failed_cores, rc)；
    auto_complete=N 表示无脚本时第 N 次 poll 起自动返回干净结果。"""

    def __init__(self, script=None, auto_complete=0):
        self.script = list(script or [])
        self.auto = auto_complete
        self.calls = []
        self.proc = None
        self.cur = None
        self._polls = 0

    @property
    def busy(self):
        return self.proc is not None

    def launch(self, test, cpuset, duration_ms, tag="t"):
        self.calls.append((test, cpuset, duration_ms, tag))
        self._polls = 0
        self.cur = {"test": test, "cores": cpuset, "yaml": ""}
        self.proc = object()

    def poll(self):
        if self.proc is None:
            return None
        self._polls += 1
        if self.script:
            det, failed, rc = self.script.pop(0)
        elif self.auto and self._polls >= self.auto:
            det, failed, rc = False, [], 0
        else:
            return None
        r = TestResult(self.cur["test"], self.cur["cores"], det, rc, failed, "")
        self.proc = None
        self.cur = None
        return r

    def kill(self):
        self.proc = None
        self.cur = None


class Guardian:
    def __init__(self, engine, pool, corestate, tempctl, scheduler,
                 log_fn=print, state_dir=os.path.join(HERE, "state"), isa=None, generator=None):
        self.engine = engine
        self.pool = pool
        self.corestate = corestate
        self.tempctl = tempctl
        self.scheduler = scheduler
        self.log_fn = log_fn
        self.state_dir = state_dir
        self.state = "online"          # online | deep_testing | retired
        self.isa = isa if isa is not None else detect_isa()
        self.generator = generator      # None 表示不调用 sdc-fuzzing；否则是 start_generation 所需的配置
        self.generation = None          # 正在运行的 sdc-fuzzing 进程及其起始时间、日志文件
        self.susp_index = 0
        self.plan = None                # 本轮巡逻的计划：[(级别, 核, 用例)]
        self.plan_pos = 0
        self.last_generation_time = 0.0
        self.deep_core = None
        self.deep_queue = []
        self.deep_hit = False
        self.verdict = Verdict.NONE
        self.last_decision = None
        self.events = []           # 事件流：periodic_catch / deep_catch / round_end
        os.makedirs(state_dir, exist_ok=True)

    def log(self, msg):
        self.log_fn(f"[{time.strftime('%F %T')}] {msg}")

    # ---- 主循环单步 ----
    def step(self, temp):
        d = self.tempctl.update(temp)
        self.last_decision = d
        self._derating_flag(d)
        self._consume_pending_events()
        if d.derating:
            if self.engine.busy:
                self.engine.kill()
                self.log(f"降载：终止测试负载（{d.tail:.1f}°C > 边界 {d.boundary:.1f}°C），等待回落")
            if self.generation is not None:
                self._stop_generation("降载")
            return
        if d.adapted:
            self.log(f"边界自适应：窗口过半高于边界 → 边界抬至 {d.boundary:.1f}°C（避免频繁降载）")
        if self.state == "retired":
            return
        if self.generation is not None:
            self._poll_generation()
            return
        if self.state == "online":
            self._online(d)
        elif self.state == "deep_testing":
            self._deep(d)

    # ---- 在线状态：定期测试（2-1）----
    def _online(self, d):
        if self.engine.busy:
            r = self.engine.poll()
            if r:
                self._periodic_result(r)
            return
        item = self.next_item()
        if item is None:
            return
        lvl, core, test = item
        if core == "*":
            cs = ",".join(str(c) for c in self.corestate.reliable_pool())
        else:
            cs = str(core)
        dur = self.scheduler.duration_ms(d)
        self.engine.launch(test, cs, dur, tag="p")
        self.log(f"定期测试[{lvl}] {test} @cpuset={cs if len(cs) < 24 else cs[:21] + '...'} dur={dur}ms")

    def next_item(self):
        """下一个要运行的用例。可疑级始终最优先；其余按本轮巡逻计划依次进行。
        一轮巡逻的计划走完（这一轮没有任何检出）时，先调用 sdc-fuzzing 为这台机器生成用例。"""
        suspicious = self.pool.suspicious_items()
        if suspicious:
            item = suspicious[self.susp_index % len(suspicious)]
            self.susp_index += 1
            if item[1] == "*" or self.corestate.status.get(int(item[1])) == Health.RELIABLE:
                return item
        if self.plan is None:
            self.plan = self.pool.round_plan(self.isa)
            self.plan_pos = 0
            counts = {}
            for lvl, _core, _test in self.plan:
                counts[lvl] = counts.get(lvl, 0) + 1
            self.log("开始一轮巡逻：" + "，".join(f"{lvl} {n} 项" for lvl, n in counts.items()))
        if self.plan_pos < len(self.plan):
            item = self.plan[self.plan_pos]
            self.plan_pos += 1
            return item
        # 一轮走完也没有检出
        self.plan = None
        self.log("这一轮的所有用例都没有检出")
        self.start_generation()
        return None

    def start_generation(self):
        """所有现成的用例都没有检出时，先统计这台机器的 OS 日志和内核日志里有多少条 panic 记录
        （sdc-fuzzing 的收集和分析步骤，在后台运行）。记录数达到 generate_min_panics 条，才让 sdc-fuzzing
        根据这些记录生成新的用例；不到这个数就不生成，下一轮巡逻结束后再判断。
        两次调用之间至少间隔配置的时间。"""
        cfg = self.generator
        if not cfg or not cfg.get("enabled"):
            return
        if time.time() - self.last_generation_time < cfg.get("cooldown_s", 21600):
            return
        script = cfg.get("script") or os.path.join(REPO_ROOT, "sdc-fuzzing", "sdc-fuzzing")
        if not os.path.exists(script):
            self.log(f"没有找到 sdc-fuzzing 程序（{script}），不能生成新用例")
            return
        out_dir = os.path.join(self.state_dir, "sdc-fuzzing-" + time.strftime("%Y%m%d-%H%M%S"))
        log_path = os.path.join(self.state_dir, "sdc-fuzzing.log")
        log = open(log_path, "a", buffering=1)
        log.write(f"\n===== {time.strftime('%F %T')} 开始统计 panic 记录 =====\n")
        self.generation = {"phase": "count", "out_dir": out_dir,
                           "proc": subprocess.Popen(
            [sys.executable, script, "--stage", "analyze", "--out", out_dir], cwd=REPO_ROOT,
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True),
            "started": time.time(), "log": log, "log_path": log_path}
        self.log("这一轮没有检出：先统计这台机器日志里的 panic 记录（sdc-fuzzing 的收集和分析步骤）")

    def _launch_generation(self, count_run):
        """panic 记录够了，让 sdc-fuzzing 生成新的用例（在后台运行，期间不发起别的测试）。
        count_run 是刚结束的统计步骤的信息（输出目录和日志文件沿用）"""
        cfg = self.generator
        gen = count_run
        log = open(gen["log_path"], "a", buffering=1)
        gen["log"].close()
        log.write(f"\n===== {time.strftime('%F %T')} 开始生成 =====\n")
        self.last_generation_time = time.time()
        self.generation = {"phase": "generate", "out_dir": gen["out_dir"],
                           "proc": subprocess.Popen(
            [sys.executable, cfg.get("script") or os.path.join(REPO_ROOT, "sdc-fuzzing", "sdc-fuzzing"),
             "--stage", "all", "--out", gen["out_dir"]], cwd=REPO_ROOT,
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True),
            "started": time.time(), "log": log, "log_path": gen["log_path"]}
        self.log(f"调用 sdc-fuzzing 为这台机器生成新的测试用例（输出目录 {gen['out_dir']}，日志 {gen['log_path']}）")

    def _poll_generation(self):
        proc, started, log = (self.generation[k] for k in ("proc", "started", "log"))
        if proc.poll() is None:
            if time.time() - started > self.generator.get("timeout_s", 7200):
                self._stop_generation("超过限定的时间")
            return
        if self.generation.get("phase") == "count":
            count_run = self.generation
            log_path = count_run["log_path"]
            log.close()
            self.generation = None
            counts = read_panic_count(os.path.join(count_run["out_dir"], "summary.json"))
            if counts is None:
                self.log(f"统计 panic 记录没有成功（sdc-fuzzing 退出码 {proc.returncode}），这次不生成新用例；"
                         f"详情见日志 {log_path}")
                return
            need = self.generator.get("min_panics", 2)
            self.log(f"日志里的 panic 记录：共 {counts['total']} 条（致命 {counts['fatal']} 条，"
                     f"可幸存 {counts['survivable']} 条）")
            if counts["total"] < need:
                self.log(f"panic 记录少于 {need} 条，不运行 sdc-fuzzing 生成用例；继续巡逻，下一轮结束后再判断")
                return
            self._launch_generation(count_run)
            return
        log.close()
        self.generation = None
        # sdc-fuzzing 会把检出测试里证明有效的生成用例写进 adapt 系列名单：重新读取名单，
        # 新加入的用例从下一轮巡逻开始运行。没有证明有效的生成用例不会进入名单，也就不会运行
        self.pool.load_static()
        check_pool(self, self.generator["binary"], getattr(self, "conf", None))
        proven = sum(1 for test in self.pool.adapt if test.startswith("sdc_fuzzing_"))
        self.log(f"sdc-fuzzing 结束（退出码 {proc.returncode}，用时 {int(time.time() - started)} 秒）。"
                 f"adapt 系列名单里有 {proven} 个 sdc-fuzzing 生成并在检出测试里证明有效的用例")

    def _stop_generation(self, reason):
        proc, log = self.generation["proc"], self.generation["log"]
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        except OSError:
            pass
        try:
            proc.wait(timeout=30)
        except Exception:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            except OSError:
                pass
        log.close()
        self.generation = None
        self.log(f"已停止 sdc-fuzzing（{reason}）")

    def _periodic_result(self, r):
        if not r.detected:
            return
        self.log(f"检出！{r.test} failed_cores={r.failed_cores}")
        entered = False
        for c in r.failed_cores:
            self.pool.mark_suspicious(c, r.test)
            self.corestate.flag_suspicious(c)
            if self.corestate.status.get(c) == Health.SUSPICIOUS:
                self.deep_core = c
                entered = True
        if entered:
            self.events.append({"type": "periodic_catch", "ts": time.time(),
                                "test": r.test, "cores": list(r.failed_cores)})
            self.deep_queue = self.pool.deep_tests_for_core(self.deep_core, self.isa)
            self.deep_hit = False
            self.state = "deep_testing"
            self.log(f"进入可疑状态：核 {self.deep_core} 深度测试 {len(self.deep_queue)} 项（可疑级，然后是活跃级）")

    # ---- 可疑状态：深度测试 + 健康分析（3）----
    def _deep(self, d):
        if self.engine.busy:
            r = self.engine.poll()
            if r and r.detected:
                self.deep_hit = True
                self.log(f"深度测试检出：{r.test}（核 {self.deep_core}）")
                self.events.append({"type": "deep_catch", "ts": time.time(), "test": r.test})
                self._finish_deep()   # 检出即确诊：短路剩余深测队列（确诊后无需继续探查）
                return
            return
        if self.deep_queue:
            lvl, test = self.deep_queue.pop(0)
            self.engine.launch(test, str(self.deep_core), self.scheduler.deep_ms, tag="d")
            self.log(f"深度测试[{lvl}] {test} @cpu{self.deep_core}")
        else:
            self._finish_deep()

    def _finish_deep(self):
        if self.deep_hit:
            self.corestate.confirm_defective(self.deep_core)
            self.verdict = self.corestate.health_analysis()
            self.log(f"健康分析：缺陷核心 {sorted(self.corestate.defective)} → {self.verdict.value}")
            if self.verdict == Verdict.RETIRE_PROCESSOR:
                self.state = "retired"
                self.log("整颗处理器退役：停止一切测试调度")
            else:
                self.state = "online"
        else:
            self.corestate.clear_suspicious(self.deep_core)
            self.log(f"深度测试全净：核 {self.deep_core} 返回可靠资源池")
            self.state = "online"
        self.events.append({"type": "round_end", "ts": time.time(),
                            "deep_hit": self.deep_hit, "verdict": self.verdict.value})
        self.corestate.export_pool(os.path.join(self.state_dir, "reliable_pool.txt"))

    # ---- 降载信号文件（应用侧集成点）----
    def _derating_flag(self, d):
        p = os.path.join(self.state_dir, "derating.flag")
        if d.derating and not os.path.exists(p):
            with open(p, "w") as f:
                f.write(f"{d.tail}\n")
                f.flush()
                os.fsync(f.fileno())
        elif not d.derating and os.path.exists(p):
            os.remove(p)

    # ---- 应用报错钩子（report-error 写入，守护消费）----
    def _consume_pending_events(self):
        p = os.path.join(self.state_dir, "pending_events.json")
        if not os.path.exists(p):
            return
        try:
            evs = json.load(open(p))
        except Exception:
            os.remove(p)
            return
        for c in evs.get("flag_suspicious", []):
            self.corestate.flag_suspicious(int(c))
            if self.corestate.status.get(int(c)) == Health.SUSPICIOUS and self.state == "online":
                self.deep_core = int(c)
                self.deep_queue = self.pool.deep_tests_for_core(int(c), self.isa)
                self.deep_hit = False
                self.state = "deep_testing"
                self.log(f"应用报错钩子：核 {c} 进入可疑状态，深度测试 {len(self.deep_queue)} 项")
        os.remove(p)


def read_panic_count(summary_path):
    """读取 sdc-fuzzing 分析步骤写出的 summary.json，返回日志里的 panic 记录数：
    {"total": 致命记录与可幸存记录之和, "fatal": 致命记录, "survivable": 可幸存记录}；读不到时返回 None"""
    try:
        with open(summary_path, encoding="utf-8") as handle:
            census = json.load(handle)["census"]
        fatal = int(census["fatal"]["total"])
        survivable = int(census["survivable"]["total"])
    except (OSError, ValueError, KeyError, TypeError):
        return None
    return {"total": fatal + survivable, "fatal": fatal, "survivable": survivable}


# ---- 温度采样 ----
def _run_ipmi_sensor_list():
    """运行 sudo ipmitool sensor list，返回它的输出；运行不了时返回 None。
    sudo 口令只从环境变量 FARRON_SUDO_PASSWORD 读取，不写进配置文件（配置文件会随仓库分发）。
    口令通过标准输入交给 sudo，不拼进命令行，也不经过 shell。"""
    pw = os.environ.get("FARRON_SUDO_PASSWORD", "")
    try:
        return subprocess.run(["sudo", "-S", "-p", "", "ipmitool", "sensor", "list"],
                              input=pw + "\n", capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.SubprocessError):
        return None


def _temp_sensors(text):
    """从 ipmitool sensor list 的输出里取出单位是摄氏度、读数是数字的传感器：[(名字, 读数)]"""
    found = []
    for line in text.splitlines():
        f = line.split("|")
        if len(f) < 3:
            continue
        name, reading, unit = f[0].strip(), f[1].strip(), f[2].strip()
        try:
            value = float(reading)
        except ValueError:
            continue
        if "deg" in unit.lower():
            found.append((name, value))
    return found


def pick_cpu_sensors(text):
    """在传感器列表里自动识别 CPU 的温度传感器，返回它们的名字。
    规则：名字里有 CPU（或者以 PROC 开头），名字表示温度（含 TEMP 或 TACORE），
    并且不是内存、供电电路的温度（名字里不含 MEM、DIMM、VDDQ、VRD、VRM）。"""
    names = []
    for name, _value in _temp_sensors(text):
        low = name.lower()
        is_cpu = "cpu" in low or low.startswith("proc")
        is_temp = "temp" in low or "tacore" in low
        is_other = any(part in low for part in ("mem", "dimm", "vddq", "vrd", "vrm"))
        if is_cpu and is_temp and not is_other:
            names.append(name)
    return names


def configured_sensors(conf):
    """配置项 ipmi_sensors 里写的传感器名字（用逗号分开）；没有填写时返回空元组"""
    return tuple(s.strip() for s in conf.get("farron", "ipmi_sensors", fallback="").split(",") if s.strip())


def ipmi_cpu_sensors(conf, text):
    """决定读哪些传感器：配置里写了就用配置的，没有写就自动识别"""
    return configured_sensors(conf) or pick_cpu_sensors(text)


def sample_temp(conf) -> float:
    src = conf.get("farron", "temp_source", fallback="tz")
    if src == "ipmi":
        text = _run_ipmi_sensor_list()
        if text is None:
            return None
        names = ipmi_cpu_sensors(conf, text)
        vals = [value for name, value in _temp_sensors(text) if name in names]
        return max(vals) if vals else None
    p = conf.get("farron", "tz_path", fallback="/sys/class/thermal/thermal_zone0/temp")
    try:
        return int(open(p).read().strip()) / 1000.0
    except Exception:
        return None


def total_cores_of(conf) -> int:
    """配置里的处理器核数；留空时取系统报告的核数。"""
    text = conf.get("farron", "total_cores", fallback="").strip()
    return int(text) if text else (os.cpu_count() or 1)


def core_online(core: int) -> bool:
    try:
        return open(f"/sys/devices/system/cpu/cpu{core}/online").read().strip() == "1"
    except OSError:
        return False


def check_pool(g, binary, conf=None):
    """用例名单里的每个用例都应当是 sdcshield 在本机能运行的：名单里没有的用例运行时只会被跳过，白白占用检测时间。
    程序还不能运行时跳过核对。"""
    available = available_tests(binary)
    if available is None:
        g.log("无法运行 sdcshield 取得用例名单，跳过用例核对")
        return
    names = [t for t, _cls in g.pool.active] + g.pool.adapt + g.pool.basic
    missing = [t for t in names if t not in available]
    if missing:
        g.log(f"用例名单里有 {len(missing)} 项不在 sdcshield 当前可运行的用例名单里"
              f"（没有登记，或者本机的芯片不能运行），已跳过：" + " ".join(missing))
    g.pool.active = [(t, cls) for t, cls in g.pool.active if t in available]
    g.pool.adapt = [t for t in g.pool.adapt if t in available]
    g.pool.basic = [t for t in g.pool.basic if t in available]
    if conf is not None and not conf.getboolean("farron", "adapt_enabled", fallback=True):
        # 离线检测脚本已经运行过 adapt 系列时：按配置不再在巡逻中重复
        g.pool.adapt = []
        g.log("按配置（adapt_enabled = false）巡逻中不运行 adapt 系列")
    g.log(f"用例核对：活跃级 {len(g.pool.active)} 项，adapt 系列 {len(g.pool.adapt)} 项，"
          f"基础级 {len(g.pool.basic)} 项，均可在本机运行")


def load_conf(path):
    # inline_comment_prefixes：支持 "key = value ; 注释" 行内注释（否则值会带上注释串）
    conf = configparser.ConfigParser(inline_comment_prefixes=(";", "#"))
    conf.read(path)
    return conf


def build_guardian(conf, engine, state_dir, isa=None, generator=None):
    # 用例名单写相对路径时相对 farron/ 目录（配置示例就是这样写的），与启动时所在的目录无关
    md = conf.get("farron", "pool_md", fallback="Testcase_Pool.md")
    md = md if os.path.isabs(md) else os.path.join(HERE, md)
    total = total_cores_of(conf)
    known = set(int(x) for x in conf.get("farron", "known_faulty", fallback="").split() if x.strip())
    return Guardian(
        engine,
        Pool(md, os.path.join(state_dir, "state.json")),
        CoreStateManager(total, known_faulty=known, state_path=os.path.join(state_dir, "corestate.json")),
        TempController(window_size=conf.getint("farron", "window_size", fallback=36),
                       boundary=conf.getfloat("farron", "boundary_init", fallback=70.0)),
        Scheduler(base_ms=conf.getint("farron", "base_ms", fallback=300000),
                  deep_ms=conf.getint("farron", "deep_ms", fallback=600000)),
        log_fn=print, state_dir=state_dir, isa=isa, generator=generator)


def log_prescreen(g, conf, state_dir, log_flagged):
    """日志预筛（用户 2026-10-25 优化指令）：阅览内核日志与 vmcore 转储，定位
    "产生大量错误的核心"（阈值 logscan_threshold）→ 隔离出可靠池 + 深度测试。
    log_flagged：已因日志证据入队的核集合（防周期重扫反复入队）。"""
    thr = conf.getint("farron", "logscan_threshold", fallback=3)
    r = logscan.prescreen(vmcore_dir=conf.get("farron", "vmcore_dir", fallback=""))
    g.log(f"日志预筛：vmcore dmesg {r['dmesg_files']} 枚可读，CPU 直接归因 {r['direct']}；"
          f"journal segfault {len(r['segfaults'])} 条 / MCE {r['mce']} 条")
    new = [(c, n) for c, n in sorted(r["direct"].items(), key=lambda x: -x[1])
           if n >= thr and c not in log_flagged]
    if new:
        p = os.path.join(state_dir, "pending_events.json")
        evs = {"flag_suspicious": []}
        if os.path.exists(p):
            try:
                evs = json.load(open(p))
            except Exception:
                pass
        evs.setdefault("flag_suspicious", []).extend(c for c, _ in new)
        with open(p, "w") as f:
            json.dump(evs, f)
            f.flush()
            os.fsync(f.fileno())
    for c, n in new:
        g.log(f"日志预筛命中：核 {c} 错误归因 {n} 次 ≥ 阈值 {thr} → 隔离出可靠池 + 深度测试")
    return r


def cmd_run(args):
    conf = load_conf(args.conf or os.path.join(HERE, "farron.conf"))
    state_dir = os.path.join(HERE, conf.get("farron", "state_dir", fallback="state"))
    cadence = conf.getint("farron", "cadence_s", fallback=5)
    binary = resolve_binary(conf)
    if args.dry_run:
        engine = FakeEngine(auto_complete=2)
    else:
        if not os.path.exists(binary):
            print(f"[{time.strftime('%F %T')}] 找不到 sdcshield 程序：{binary}。请先在仓库根目录构建，"
                  "或在配置里用 sdcshield 指定程序的位置")
            return
        engine = TestEngine(binary, os.path.join(state_dir, "runs"))
    generator = None
    if not args.dry_run:
        generator = {"enabled": conf.getboolean("farron", "generate_enabled", fallback=True),
                     "cooldown_s": conf.getint("farron", "generate_cooldown_s", fallback=21600),
                     "timeout_s": conf.getint("farron", "generate_timeout_s", fallback=7200),
                     "min_panics": conf.getint("farron", "generate_min_panics", fallback=2),
                     "binary": binary}
    g = build_guardian(conf, engine, state_dir, generator=generator)
    check_pool(g, binary, conf)
    g.conf = conf
    proven = sum(1 for test in g.pool.adapt if test.startswith("sdc_fuzzing_"))
    if proven:
        g.log(f"adapt 系列名单里有 {proven} 个 sdc-fuzzing 生成并在检出测试里证明有效的用例")
    classes = {}
    for _t, cls in g.pool.active:
        classes[cls] = classes.get(cls, 0) + 1
    g.log("本机的指令集：" + "、".join(k.upper() for k in ("sve2", "sve", "neon") if g.isa.get(k))
          + "；活跃级按这个顺序使用：" + " → ".join(f"{cls} 类 {classes.get(cls, 0)} 项" for cls in class_order(g.isa)))
    g.corestate.export_pool(os.path.join(state_dir, "reliable_pool.txt"))
    g.log(f"farron 启动 mode={'dry-run' if args.dry_run else 'real'} "
          f"pool={len(g.corestate.reliable_pool())} 核 boundary={g.tempctl.boundary}°C "
          f"sdcshield={binary} 温度源={conf.get('farron', 'temp_source', fallback='tz')}")
    if conf.get("farron", "temp_source", fallback="tz") == "ipmi":
        # 启动时先识别这台机器上的温度传感器，并把结果打印出来
        text = _run_ipmi_sensor_list()
        if text is None:
            g.log("温度传感器识别：无法运行 sudo ipmitool sensor list，读不到温度。"
                  "请确认已经安装 ipmitool，并且把 sudo 口令放在环境变量 FARRON_SUDO_PASSWORD 里")
        else:
            names = ipmi_cpu_sensors(conf, text)
            if names:
                how = "按配置项 ipmi_sensors" if configured_sensors(conf) else "自动识别"
                g.log(f"温度传感器识别（{how}）：" + "、".join(names) + "（取其中最高的读数）")
            else:
                g.log("温度传感器识别：没有找到 CPU 的温度传感器，读不到温度。这台机器上单位是摄氏度的传感器有："
                      + ("、".join(name for name, _v in _temp_sensors(text)) or "无")
                      + "。可以在配置文件里用 ipmi_sensors 写出要读取的传感器名字")
    log_flagged = set()
    scan_every = conf.getint("farron", "logscan_interval_s", fallback=600)
    last_scan_t = 0.0
    if conf.getboolean("farron", "logscan_enabled", fallback=True):
        log_prescreen(g, conf, state_dir, log_flagged)
        last_scan_t = time.time()
    synth_path = os.path.join(state_dir, "synthetic_temp.txt")
    synth = None
    if args.dry_run and os.path.exists(synth_path):
        synth = [float(x) for x in open(synth_path) if x.strip()]
    i = 0
    unreadable = 0
    try:
        while True:
            if synth is not None:
                temp = synth[i % len(synth)]
                i += 1
            else:
                temp = sample_temp(conf)
            if temp is None:
                # 读不到温度时守护不会推进任何测试。连续一分钟读不到就说明原因，只提示一次
                unreadable += 1
                if unreadable == max(1, 60 // max(cadence, 1)):
                    g.log("警告：连续一分钟读不到温度，守护没有推进任何测试。请检查配置里的 temp_source、"
                          "tz_path；用 ipmi 时需要能运行 sudo ipmitool，并在环境变量 FARRON_SUDO_PASSWORD "
                          "里提供 sudo 口令")
                time.sleep(cadence)
                continue
            unreadable = 0
            g.step(temp)
            if (scan_every and last_scan_t
                    and time.time() - last_scan_t >= scan_every
                    and conf.getboolean("farron", "logscan_enabled", fallback=True)):
                log_prescreen(g, conf, state_dir, log_flagged)
                last_scan_t = time.time()
            time.sleep(cadence)
    except KeyboardInterrupt:
        g.log("farron 退出（KeyboardInterrupt）")


def cmd_status(_args):
    state_dir = os.path.join(HERE, "state")
    for name in ("state.json", "corestate.json"):
        p = os.path.join(state_dir, name)
        if os.path.exists(p):
            print(f"== {name} ==")
            print(open(p).read())
    p = os.path.join(state_dir, "reliable_pool.txt")
    if os.path.exists(p):
        pool = open(p).read().split()
        print(f"== reliable_pool（{len(pool)} 核）==")
        print(" ".join(pool))


def cmd_report_error(args):
    state_dir = os.path.join(HERE, "state")
    os.makedirs(state_dir, exist_ok=True)
    p = os.path.join(state_dir, "pending_events.json")
    evs = {"flag_suspicious": []}
    if os.path.exists(p):
        try:
            evs = json.load(open(p))
        except Exception:
            pass
    evs.setdefault("flag_suspicious", []).append(args.core)
    with open(p, "w") as f:
        json.dump(evs, f)
        f.flush()
        os.fsync(f.fileno())
    print(f"已登记：核 {args.core} 异常（守护循环将消费并进入可疑状态）→ {p}")


def cmd_demo(_args):
    """合成场景叙述：正常定期测试 → 核 7 检出 → 可疑级标记 → 深度测试再检出 → 确诊 →
    健康分析（122 已知缺陷 + 7 = 2 核 → 整颗处理器退役）。"""
    import tempfile
    tmp = tempfile.mkdtemp(prefix="farron_demo_")
    eng = FakeEngine(script=[(True, [7], 0), (True, [7], 0)] + [(False, [], 0)] * 39)
    conf = configparser.ConfigParser()
    conf["farron"] = {"total_cores": "128", "known_faulty": "122",
                      "window_size": "36", "boundary_init": "70.0",
                      "base_ms": "300000", "deep_ms": "600000"}
    g = build_guardian(conf, eng, tmp)
    g.corestate.export_pool(os.path.join(tmp, "reliable_pool.txt"))
    g.log("demo 开始：128 核，已知故障核 {122}，边界 70°C")
    for t in [60.0] * 250:
        g.step(t)
    g.log(f"demo 结束：state={g.state} verdict={g.verdict.value} "
          f"suspicious={g.pool.suspicious} 引擎调用数={len(eng.calls)}")


def cmd_perf(args):
    """性能实测（用户 2026-10-25 指令）：连续 --hours 小时狩猎；检出 122 SDC → 走完深度诊断
    与健康分析 → 确诊核重置回池（"重新再来一次"）→ 继续狩猎；统计轮数/事件/降载/边界轨迹。
    与生产形态的差异（性能实测专用，启动日志注明）：known_faulty 置空（122 入池当猎物）、
    deep_ms=30s（40 项深测 ≤20min）、深度检出即短路确诊。"""
    hours = float(args.hours)
    state_dir = os.path.join(HERE, "state_perf")
    os.makedirs(state_dir, exist_ok=True)
    conf = load_conf(os.path.join(HERE, "farron.conf"))
    bin_path = resolve_binary(conf)
    cadence = conf.getint("farron", "cadence_s", fallback=5)
    engine = TestEngine(bin_path, os.path.join(state_dir, "runs"))
    pool = Pool(os.path.join(HERE, "Testcase_Pool.md"), os.path.join(state_dir, "state.json"))
    corestate = CoreStateManager(total_cores_of(conf),
                                  known_faulty=set(),
                                  state_path=os.path.join(state_dir, "corestate.json"))
    for c in list(corestate.defective):      # 上次 perf 残留复位
        corestate.status[c] = Health.RELIABLE
        corestate.defective.discard(c)
    corestate.save_state()
    tempctl = TempController(window_size=conf.getint("farron", "window_size", fallback=36),
                             boundary=conf.getfloat("farron", "boundary_init", fallback=70.0))
    sched = Scheduler(base_ms=conf.getint("farron", "base_ms", fallback=300000),
                      deep_ms=args.deep_ms)
    logf = open(os.path.join(state_dir, "farron.log"), "a", buffering=1)

    def logf_fn(m):
        logf.write(m + "\n")
        logf.flush()
        os.fsync(logf.fileno())
        print(m, flush=True)

    g = Guardian(engine, pool, corestate, tempctl, sched, log_fn=logf_fn, state_dir=state_dir)
    corestate.export_pool(os.path.join(state_dir, "reliable_pool.txt"))
    watch_core = conf.get("farron", "perf_watch_core", fallback="").strip()
    g.log(f"PERF 开始：{hours}h，{corestate.total_cores} 核全池（已知故障核也入池当作狩猎目标），"
          f"base={sched.base_ms}ms deep={sched.deep_ms}ms boundary={tempctl.boundary}°C")
    if conf.getboolean("farron", "logscan_enabled", fallback=True):
        log_prescreen(g, conf, state_dir, set())
    t_start = time.time()
    deadline = t_start + hours * 3600
    rounds = []
    events_seen = 0
    derate_on = False
    derate_episodes = 0
    derate_secs = 0.0
    derate_since = None
    aborted = None
    try:
        while time.time() < deadline:
            if watch_core and not core_online(int(watch_core)):
                aborted = f"cpu{watch_core} offline（狩猎目标核不在线）"
                g.log(f"PERF 中止：{aborted}")
                break
            t = sample_temp(conf)
            if t is None:
                time.sleep(cadence)
                continue
            g.step(t)
            d = g.last_decision
            if d:
                if d.derating and not derate_on:
                    derate_on = True
                    derate_episodes += 1
                    derate_since = time.time()
                elif not d.derating and derate_on:
                    derate_on = False
                    derate_secs += time.time() - derate_since
            while events_seen < len(g.events):
                ev = g.events[events_seen]
                events_seen += 1
                if ev["type"] == "periodic_catch":
                    rounds.append({"catch_ts": ev["ts"], "test": ev["test"], "cores": ev["cores"]})
                    g.log(f"PERF 轮次 #{len(rounds)}：周期捕获 {ev['test']} cores={ev['cores']}")
                elif ev["type"] == "deep_catch":
                    if rounds:
                        rounds[-1]["deep_catch"] = ev["test"]
                elif ev["type"] == "round_end":
                    if rounds:
                        rounds[-1].update(end_ts=ev["ts"], deep_hit=ev["deep_hit"],
                                           verdict=ev["verdict"],
                                           duration=round(ev["ts"] - rounds[-1]["catch_ts"]))
                    g.log(f"PERF 轮次结束：deep_hit={ev['deep_hit']} verdict={ev['verdict']}"
                          f"（确诊核重置回池，重新再来一次）")
                    for c in list(corestate.defective):
                        corestate.status[c] = Health.RELIABLE
                        corestate.defective.discard(c)
                    corestate.save_state()
                    corestate.export_pool(os.path.join(state_dir, "reliable_pool.txt"))
                    if g.state == "retired":
                        aborted = "RETIRE 判定出现（≥2 缺陷核）——待人工裁决"
                        g.log(f"PERF 中止：{aborted}")
                        break
            time.sleep(cadence)
    except KeyboardInterrupt:
        aborted = "KeyboardInterrupt"
    if engine.busy:
        engine.kill()
    total_events = sum(1 for e in g.events if e["type"] in ("periodic_catch", "deep_catch"))
    deep_confirms = sum(1 for r in rounds if r.get("deep_hit"))
    lines = [
        "FARRON PERF RESULT",
        f"window: {time.strftime('%F %T', time.localtime(t_start))} → {time.strftime('%F %T')}"
        f"（wall {round((time.time()-t_start)/3600, 2)}h，aborted={aborted}）",
        f"rounds（周期捕获轮数）: {len(rounds)}",
        f"deep_confirms（深测确诊）: {deep_confirms}",
        f"total_sdc_events（周期+深测检出）: {total_events}",
        f"derating_episodes: {derate_episodes}（累计 {round(derate_secs)}s）",
        f"temp_boundary_final: {tempctl.boundary}°C",
        f"tests_launched: {engine.seq}",
        "rounds_detail:",
    ]
    for i, r in enumerate(rounds, 1):
        lines.append(f"  #{i} {time.strftime('%T', time.localtime(r['catch_ts']))} "
                     f"{r['test']} cores={r['cores']} deep_hit={r.get('deep_hit')} "
                     f"deep_catch={r.get('deep_catch', '-')} verdict={r.get('verdict')} "
                     f"dur={r.get('duration', '-')}s")
    text = "\n".join(lines)
    g.log("PERF 结束，结果：\n" + text)
    with open(os.path.join(state_dir, "PERF_RESULT.txt"), "w") as f:
        f.write(text + "\n")
        f.flush()
        os.fsync(f.fileno())


def main():
    ap = argparse.ArgumentParser(description="farron 运行时 SDC 守护")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_run = sub.add_parser("run")
    p_run.add_argument("--dry-run", action="store_true")
    p_run.add_argument("--conf")
    p_run.set_defaults(func=cmd_run)
    p_st = sub.add_parser("status")
    p_st.set_defaults(func=cmd_status)
    p_re = sub.add_parser("report-error")
    p_re.add_argument("--core", type=int, required=True)
    p_re.set_defaults(func=cmd_report_error)
    p_dm = sub.add_parser("demo")
    p_dm.set_defaults(func=cmd_demo)
    p_pf = sub.add_parser("perf")
    p_pf.add_argument("--hours", type=float, default=5.0)
    p_pf.add_argument("--deep-ms", type=int, default=30000)
    p_pf.set_defaults(func=cmd_perf)
    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
