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
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tempctl import TempController
from pool import Pool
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
                 log_fn=print, state_dir=os.path.join(HERE, "state")):
        self.engine = engine
        self.pool = pool
        self.corestate = corestate
        self.tempctl = tempctl
        self.scheduler = scheduler
        self.log_fn = log_fn
        self.state_dir = state_dir
        self.state = "online"          # online | deep_testing | retired
        self.pq_index = 0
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
            return
        if d.adapted:
            self.log(f"边界自适应：窗口过半高于边界 → 边界抬至 {d.boundary:.1f}°C（避免频繁降载）")
        if self.state == "retired":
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
        q = self.pool.priority_tests()
        if not q:
            return
        for _ in range(len(q)):
            lvl, core, test = q[self.pq_index % len(q)]
            self.pq_index += 1
            if core == "*":
                cs = ",".join(str(c) for c in self.corestate.reliable_pool())
                break
            if self.corestate.status.get(int(core)) == Health.RELIABLE:
                cs = str(core)
                break
        else:
            return
        dur = self.scheduler.duration_ms(d)
        self.engine.launch(test, cs, dur, tag="p")
        self.log(f"定期测试[{lvl}] {test} @cpuset={cs if len(cs) < 24 else cs[:21] + '...'} dur={dur}ms")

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
            self.deep_queue = self.pool.deep_tests_for_core(self.deep_core)
            self.deep_hit = False
            self.state = "deep_testing"
            self.log(f"进入可疑状态：核 {self.deep_core} 深度测试 {len(self.deep_queue)} 项（可疑级+活跃级）")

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
                self.deep_queue = self.pool.deep_tests_for_core(int(c))
                self.deep_hit = False
                self.state = "deep_testing"
                self.log(f"应用报错钩子：核 {c} 进入可疑状态，深度测试 {len(self.deep_queue)} 项")
        os.remove(p)


# ---- 温度采样 ----
def sample_temp(conf) -> float:
    src = conf.get("farron", "temp_source", fallback="tz")
    if src == "ipmi":
        # sudo 口令只从环境变量 FARRON_SUDO_PASSWORD 读取，不写进配置文件（配置文件会随仓库分发）。
        # 口令通过标准输入交给 sudo，不拼进命令行，也不经过 shell
        pw = os.environ.get("FARRON_SUDO_PASSWORD", "")
        try:
            out = subprocess.run(["sudo", "-S", "-p", "", "ipmitool", "sensor", "list"],
                                 input=pw + "\n", capture_output=True, text=True, timeout=30).stdout
        except (OSError, subprocess.SubprocessError):
            return None
        vals = []
        for line in out.splitlines():
            if line.startswith(("CPU1 TACORE Temp", "CPU2 TACORE Temp")):
                f = line.split("|")
                if len(f) > 1:
                    try:
                        vals.append(float(f[1].strip()))
                    except ValueError:
                        pass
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


def check_pool(g, binary):
    """用例名单里的每个用例都应当是 sdcshield 在本机能运行的：名单里没有的用例运行时只会被跳过，白白占用检测时间。
    程序还不能运行时跳过核对。"""
    available = available_tests(binary)
    if available is None:
        g.log("无法运行 sdcshield 取得用例名单，跳过用例核对")
        return
    missing = [t for t in g.pool.active + g.pool.basic if t not in available]
    if missing:
        g.log(f"用例名单里有 {len(missing)} 项不在 sdcshield 当前可运行的用例名单里"
              f"（没有登记，或者本机的芯片不能运行），已跳过：" + " ".join(missing))
    g.pool.active = [t for t in g.pool.active if t in available]
    g.pool.basic = [t for t in g.pool.basic if t in available]
    g.log(f"用例核对：活跃级 {len(g.pool.active)} 项，基础级 {len(g.pool.basic)} 项，均已在 sdcshield 中登记")


def load_conf(path):
    # inline_comment_prefixes：支持 "key = value ; 注释" 行内注释（否则值会带上注释串）
    conf = configparser.ConfigParser(inline_comment_prefixes=(";", "#"))
    conf.read(path)
    return conf


def build_guardian(conf, engine, state_dir):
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
        log_fn=print, state_dir=state_dir)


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
    g = build_guardian(conf, engine, state_dir)
    check_pool(g, binary)
    g.corestate.export_pool(os.path.join(state_dir, "reliable_pool.txt"))
    g.log(f"farron 启动 mode={'dry-run' if args.dry_run else 'real'} "
          f"pool={len(g.corestate.reliable_pool())} 核 boundary={g.tempctl.boundary}°C "
          f"sdcshield={binary} 温度源={conf.get('farron', 'temp_source', fallback='tz')}")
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
