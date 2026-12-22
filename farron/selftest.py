#!/usr/bin/env python3
"""farron selftest：单元（tempctl/pool/corestate/scheduler）+ 集成（Guardian 全链路）。
运行：python3 farron/selftest.py"""
import configparser
import os
import shutil
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from tempctl import TempController, TempDecision
from pool import Pool, class_order
from corestate import Health, Verdict, CoreStateManager
from scheduler import Scheduler, TestEngine
from farron import Guardian, FakeEngine, resolve_binary, check_pool, build_guardian, REPO_ROOT, sample_temp, pick_cpu_sensors, read_panic_count
import logscan
from logscan import extract_cpu_counts, scan_lines

MD_PATH = os.path.join(HERE, "Testcase_Pool.md")


class TempControllerTest(unittest.TestCase):
    def test_majority_above_raises_boundary_then_tail_not_derating(self):
        c = TempController(window_size=4, boundary=70.0)
        r = c.update(75.0)   # 1/1 过半 → 边界抬到 75；tail==75 不超 → 不降载
        self.assertTrue(r.adapted)
        self.assertEqual(r.boundary, 75.0)
        self.assertFalse(r.derating)

    def test_minority_above_no_adapt_tail_over_derates(self):
        c = TempController(window_size=4, boundary=70.0)
        for t in (60, 60, 60):
            c.update(t)
        r = c.update(71.0)   # 1/4 不过半 → 不调边界；tail 71>70 → 降载
        self.assertFalse(r.adapted)
        self.assertTrue(r.derating)

    def test_derating_clears_when_tail_back_below(self):
        c = TempController(window_size=4, boundary=70.0)
        c.update(60)
        self.assertTrue(c.update(71).derating)
        self.assertFalse(c.update(69).derating)   # 回落到边界以下解除

    def test_window_evicts_old_records(self):
        c = TempController(window_size=3, boundary=70.0)
        for t in (80, 80, 80):
            c.update(t)                            # 边界已抬到 80
        c.update(50); c.update(50)                 # 窗口滑出 80，多数 50 不再触发自适应
        r = c.update(50)
        self.assertFalse(r.adapted)
        self.assertFalse(r.derating)

    def test_sustained_hot_soak_raises_boundary_and_stops_derating(self):
        """热浸没：持续高温过半 → 抬边界 → 避免频繁降载（规格②(1) 本意）。"""
        c = TempController(window_size=8, boundary=70.0)
        derates = []
        for t in [60, 60, 60, 60, 75, 75, 75, 75, 75, 75, 75, 75]:
            derates.append(c.update(t).derating)
        self.assertTrue(any(derates))              # 前期降载
        self.assertFalse(derates[-1])              # 边界抬到 75 后不再降载
        self.assertEqual(c.boundary, 75.0)


def names_of(pool):
    return [t for t, _cls in pool.active] + pool.adapt + pool.basic


class SampleTempTest(unittest.TestCase):
    """ipmi 方式读温度：按配置里的传感器名字取最高的读数"""

    def read(self, sensors, text):
        import subprocess
        import unittest.mock as mock
        conf = configparser.ConfigParser()
        conf["farron"] = {"temp_source": "ipmi"}
        if sensors is not None:
            conf["farron"]["ipmi_sensors"] = sensors
        with mock.patch("farron.subprocess.run",
                        return_value=subprocess.CompletedProcess([], 0, stdout=text)):
            return sample_temp(conf)

    def test_configured_sensor_names(self):
        text = "CPU1_TEMP | 61.000 | degrees C | ok\nCPU4_TEMP | 80.500 | degrees C | ok\nInlet | 30.000\n"
        self.assertEqual(self.read("CPU1_TEMP, CPU4_TEMP", text), 80.5)

    def test_default_sensor_names(self):
        text = "CPU1 TACORE Temp | 55.000 | degrees C | ok\nCPU2 TACORE Temp | 57.000 | degrees C | ok\n"
        self.assertEqual(self.read(None, text), 57.0)

    def test_no_matching_sensor_gives_none(self):
        self.assertIsNone(self.read("CPU1_TEMP", "Inlet | 30.000\n"))

    KUNPENG_920 = ("INPUT_TEMP | 26.000 | degrees C | ok\nCPU1_TEMP | 80.000 | degrees C | ok\n"
                   "CPU2_TEMP | 70.000 | degrees C | ok\nCPU3_TEMP | 61.000 | degrees C | ok\n"
                   "CPU4_TEMP | 50.000 | degrees C | ok\nCPU5_TEMP | na | degrees C | na\n"
                   "CPU1 MEM Temp | 54.000 | degrees C | ok\nCPU1 VDDQ Temp | 44.000 | degrees C | ok\n"
                   "CPU1 VRD Temp | 95.000 | degrees C | ok\n1711 Core Temp | 55.000 | degrees C | ok\n")
    KUNPENG_920B = ("CPU1 TACORE Temp | 55.000 | degrees C | ok\nCPU2 TACORE Temp | 57.000 | degrees C | ok\n"
                    "CPU2 0V9_TACORE | 0.810 | Volts | ok\n")

    def test_auto_detect_on_kunpeng_920(self):
        self.assertEqual(pick_cpu_sensors(self.KUNPENG_920),
                         ["CPU1_TEMP", "CPU2_TEMP", "CPU3_TEMP", "CPU4_TEMP"])

    def test_auto_detect_on_kunpeng_920b(self):
        self.assertEqual(pick_cpu_sensors(self.KUNPENG_920B), ["CPU1 TACORE Temp", "CPU2 TACORE Temp"])

    def test_auto_detect_is_used_when_not_configured(self):
        self.assertEqual(self.read(None, self.KUNPENG_920), 80.0)
        self.assertEqual(self.read(None, self.KUNPENG_920B), 57.0)

    def test_no_cpu_sensor_gives_none(self):
        self.assertIsNone(self.read(None, "Inlet Temp | 30.000 | degrees C | ok\n"))

    def test_password_goes_through_stdin_only(self):
        import subprocess
        import unittest.mock as mock
        conf = configparser.ConfigParser()
        conf["farron"] = {"temp_source": "ipmi"}
        with mock.patch("farron.subprocess.run",
                        return_value=subprocess.CompletedProcess([], 0, stdout="")) as run, \
                mock.patch.dict(os.environ, {"FARRON_SUDO_PASSWORD": "secret"}):
            self.assertIsNone(sample_temp(conf))
        self.assertEqual(run.call_args.kwargs["input"], "secret\n")
        self.assertNotIn("secret", " ".join(run.call_args.args[0]))


FAKE_SDC_FUZZING = """
import json, os, sys
stage = sys.argv[sys.argv.index("--stage") + 1]
out = sys.argv[sys.argv.index("--out") + 1]
os.makedirs(out, exist_ok=True)
if stage == "analyze":
    with open(os.path.join(out, "summary.json"), "w") as handle:
        json.dump({"census": {"fatal": {"total": %d}, "survivable": {"total": %d}}}, handle)
    sys.exit(0)
md = os.environ.get("FAKE_POOL_MD")               # 模拟“有效的用例写进了 adapt 名单”
if md:
    import re
    text = open(md).read()
    block = re.search(r"(## 附二：adapt 系列.*?```[a-z]*\\n)(.*?)(```)", text, re.S)
    open(md, "w").write(text[:block.end(1)] + block.group(2) + "sdc_fuzzing_new\\n" + text[block.start(3):])
with open(os.path.join(out, "generated.marker"), "w") as handle:
    handle.write("x")
print("生成 1 个用例，保留 1 个")
"""


class PoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.pool = Pool(MD_PATH, os.path.join(self.tmp, "state.json"))

    def test_seed_from_md(self):
        # 活跃级 = 原有 97 项（0104 的 39 项 + 0102 登记册里仓库中现有的 50 项 + 0203 的 8 项，去重后）
        # + 用户 2026-12-21 指定加入的 13 项 = 110 项
        names = [n for n, _cls in self.pool.active]
        self.assertEqual(len(names), 110)
        self.assertEqual(len(set(names)), 110)                           # 没有重复
        classes = {}
        for _n, cls in self.pool.active:
            classes[cls] = classes.get(cls, 0) + 1
        self.assertEqual(classes, {"sve2": 3, "sve": 40, "neon": 43, "nonsimd": 24})
        self.assertEqual(self.pool.adapt, ["adaptive_ldp_stp", "adaptive_ldp_stp_0203",
                                           "adaptive_ldp_stp_intr",
                                           "adaptive_ldp_stp_intr_l2", "adaptive_l3_sdc", "adaptive_mem_sdc"])
        self.assertEqual(len(self.pool.basic), 19)
        self.assertIn("mrn_reloaded_sve", self.pool.basic)              # 勘误后归基础级

    def test_class_order_follows_the_machine_instruction_sets(self):
        # 有 SVE2 先 SVE2 类，然后 SVE 类；没有 SVE2 有 SVE 先 SVE 类；都没有先用 NEON 类；非 SIMD 类总是最后
        order = class_order
        self.assertEqual(order({"sve2": True, "sve": True, "neon": True}), ["sve2", "sve", "neon", "nonsimd"])
        self.assertEqual(order({"sve2": False, "sve": True, "neon": True}), ["sve", "neon", "nonsimd"])
        self.assertEqual(order({"sve2": False, "sve": False, "neon": True}), ["neon", "nonsimd"])
        self.assertEqual(order({}), ["nonsimd"])

    def test_round_plan_order(self):
        # 一轮巡逻：活跃级（按机器的顺序）→ adapt 系列 → 基础级
        plan = self.pool.round_plan({"sve": True, "neon": True})
        levels = list(dict.fromkeys(lvl for lvl, _core, _test in plan))
        self.assertEqual(levels, ["活跃级(sve)", "活跃级(neon)", "活跃级(nonsimd)", "adapt 系列", "基础级"])
        counts = {}
        for lvl, _core, _test in plan:
            counts[lvl] = counts.get(lvl, 0) + 1
        self.assertEqual(counts, {"活跃级(sve)": 40, "活跃级(neon)": 43, "活跃级(nonsimd)": 24,
                                  "adapt 系列": 6, "基础级": 19})
        self.assertTrue(all(core == "*" for _lvl, core, _test in plan))   # 都在可靠池的全部核上运行

    def test_adapt_level_can_be_turned_off(self):
        # 整体运行方法：adapt 系列在第一步单独运行过之后，巡逻里不再重复
        import configparser
        conf = configparser.ConfigParser()
        conf["farron"] = {"adapt_enabled": "false"}
        tmp = tempfile.mkdtemp()
        g = Guardian(FakeEngine(), Pool(MD_PATH, os.path.join(tmp, "state.json")), CoreStateManager(4),
                     TempController(), Scheduler(), log_fn=lambda _m: None, state_dir=tmp)
        import unittest.mock as mock
        with mock.patch("farron.available_tests", return_value=set(names_of(g.pool))):
            check_pool(g, "/nonexistent/sdcshield", conf)
        self.assertEqual(g.pool.adapt, [])
        self.assertEqual([lvl for lvl, _c, _t in g.pool.round_plan(g.isa)][-2], "基础级")

    def test_generated_tests_run_only_when_listed_in_adapt(self):
        # sdc-fuzzing 生成的用例只有在检出测试里证明有效、写进了 adapt 系列名单之后才会运行；
        # 不再按名字前缀把所有生成的用例自动排进巡逻
        self.assertFalse(hasattr(self.pool, "refresh_generated"))
        levels = [lvl for lvl, _core, _test in self.pool.round_plan({"neon": True})]
        self.assertNotIn("生成级", levels)
        self.assertNotIn("sdc_fuzzing_", " ".join(test for _lvl, _core, test in self.pool.round_plan({})))

    def test_mark_suspicious_and_priority(self):
        self.assertTrue(self.pool.mark_suspicious(7, "movbe_sve"))
        self.assertFalse(self.pool.mark_suspicious(7, "movbe_sve"))       # 幂等
        self.assertEqual(self.pool.suspicious_items(), [("可疑级", 7, "movbe_sve")])

    def test_deep_tests_for_core(self):
        self.pool.mark_suspicious(7, "movbe_sve")
        d = self.pool.deep_tests_for_core(7, {"sve": True, "neon": True})
        self.assertEqual(d[0], ("可疑级", "movbe_sve"))                    # 该核的可疑级用例最优先
        self.assertEqual(len(d), 1 + 40 + 43 + 24)                        # 可疑 1 + 活跃级 107（这台机器没有 SVE2）
        self.assertEqual(d[1], ("活跃级(sve)", "movbe_sve"))               # 然后是活跃级，按机器的顺序
        self.assertEqual(d[40][0], "活跃级(sve)")
        self.assertEqual(d[41][0], "活跃级(neon)")

    def test_state_roundtrip(self):
        self.pool.mark_suspicious(7, "movbe_sve")
        p2 = Pool(MD_PATH, self.pool.state_path)
        self.assertEqual(p2.suspicious, {"7": ["movbe_sve"]})


class CoreStateTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def test_known_faulty_excluded(self):
        cm = CoreStateManager(128, known_faulty={122},
                              state_path=os.path.join(self.tmp, "cs.json"))
        self.assertNotIn(122, cm.reliable_pool())
        self.assertEqual(len(cm.reliable_pool()), 127)

    def test_known_plus_new_defective_retires(self):
        cm = CoreStateManager(128, known_faulty={122},
                              state_path=os.path.join(self.tmp, "cs.json"))
        cm.flag_suspicious(7)
        cm.confirm_defective(7)
        self.assertEqual(cm.health_analysis(), Verdict.RETIRE_PROCESSOR)  # 2 核 → 退役

    def test_fresh_machine_single_defective_masks(self):
        cm = CoreStateManager(128, known_faulty=set(),
                              state_path=os.path.join(self.tmp, "c2.json"))
        cm.confirm_defective(7)
        self.assertEqual(cm.health_analysis(), Verdict.MASK_CORES)   # 1<2 → 屏蔽
        self.assertNotIn(7, cm.reliable_pool())
        self.assertIn(8, cm.reliable_pool())

    def test_clean_suspicious_returns_to_pool(self):
        cm = CoreStateManager(128, known_faulty={122},
                              state_path=os.path.join(self.tmp, "cs.json"))
        cm.flag_suspicious(7)
        cm.clear_suspicious(7)
        self.assertIn(7, cm.reliable_pool())


class SchedulerTest(unittest.TestCase):
    def test_duration_scales_with_temp_ratio(self):
        s = Scheduler(base_ms=300000)
        self.assertEqual(s.duration_ms(TempDecision(False, 70, 70, 36, False)), 300000)   # 1.0×
        self.assertEqual(s.duration_ms(TempDecision(False, 70, 140, 36, False)), 600000)  # 2.0× 封顶
        self.assertEqual(s.duration_ms(TempDecision(False, 70, 35, 36, False)), 150000)   # 0.5× 下限
        self.assertEqual(s.duration_ms(TempDecision(False, 70, 84, 36, False)), 360000)   # 1.2×

    def test_engine_error_line_rules(self):
        self.assertTrue(TestEngine.line_has_error("  result: fail"))
        self.assertTrue(TestEngine.line_has_error("  result: crash"))
        self.assertTrue(TestEngine.line_has_error("  { level: error, text: 'E> x' }"))
        self.assertTrue(TestEngine.line_has_error("exit: fail"))
        self.assertTrue(TestEngine.line_has_error("E> Failed at tests/...: data miscompare"))
        self.assertFalse(TestEngine.line_has_error("  result: pass"))
        self.assertFalse(TestEngine.line_has_error("exit: pass"))
        self.assertFalse(TestEngine.line_has_error("  state: { seed: 'x', iteration: 3 }"))

    def test_parse_failed_cores_from_yaml_shape(self):
        with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as f:
            f.write("  threads:\n  - thread: 122\n    id: { logical: 122, package: 1 }\n"
                    "    state: failed\n  - thread: 0\n"
                    "    id: { logical: 0, package: 0 }\n    state: passed\n")
            path = f.name
        self.assertEqual(TestEngine.parse_failed_cores(path), [122])
        os.unlink(path)


class GuardianTest(unittest.TestCase):
    def make(self, script=None, auto=0):
        tmp = tempfile.mkdtemp(prefix="farron_test_")
        eng = FakeEngine(script=script, auto_complete=auto)
        pool = Pool(MD_PATH, os.path.join(tmp, "state.json"))
        cs = CoreStateManager(128, known_faulty={122}, state_path=os.path.join(tmp, "cs.json"))
        tc = TempController(window_size=36, boundary=70.0)
        sch = Scheduler(base_ms=300000, deep_ms=600000)
        # 指令集固定为“只有 NEON”，测试结果不随运行自检的机器变化
        g = Guardian(eng, pool, cs, tc, sch, log_fn=lambda m: None, state_dir=tmp,
                     isa={"sve2": False, "sve": False, "neon": True})
        return g, eng

    def test_full_chain_retire(self):
        """定期测试核 7 检出 → 可疑级标记 → 深度测试再检出 → 确诊 → 122+7=2 → 退役。"""
        g, eng = self.make(script=[(True, [7], 0), (True, [7], 0)])
        for t in [60.0] * 250:
            g.step(t)
        self.assertEqual(g.corestate.status[7], Health.DEFECTIVE)
        self.assertEqual(g.verdict, Verdict.RETIRE_PROCESSOR)
        self.assertEqual(g.state, "retired")
        first = eng.calls[0][0]
        self.assertEqual(g.pool.suspicious, {"7": [first]})
        # 深度检出即短路确诊：仅 1 次深测 @cpu7（剩余队列跳过）
        deep_calls = [c for c in eng.calls if c[1] == "7"]
        self.assertEqual(len(deep_calls), 1)
        self.assertEqual(g.events[0]["type"], "periodic_catch")
        self.assertEqual(g.events[-1]["type"], "round_end")
        self.assertEqual(g.events[-1]["verdict"], "retire_processor")

    def test_full_chain_clean_returns(self):
        """深度测试全净 → 核返回可靠池，继续在线定期测试。"""
        g, eng = self.make(script=[(True, [7], 0)], auto=2)      # 之后的每次运行都在第 2 次轮询时干净结束
        for t in [60.0] * 2000:
            g.step(t)
        self.assertEqual(g.corestate.status[7], Health.RELIABLE)
        self.assertIn(7, g.corestate.reliable_pool())
        self.assertEqual(g.state, "online")

    def test_patrol_goes_through_the_whole_plan_then_calls_sdc_fuzzing(self):
        # 一轮巡逻里所有用例都没有检出 → 调用 sdc-fuzzing 生成新用例 → 生成的用例排在下一轮的最后
        import unittest.mock as mock
        tmp = tempfile.mkdtemp(prefix="farron_gen_")
        script = os.path.join(tmp, "fake_sdc_fuzzing")
        with open(script, "w") as handle:
            handle.write(FAKE_SDC_FUZZING % (1, 2))                            # panic 记录共 3 条
        md = os.path.join(tmp, "Testcase_Pool.md")
        shutil.copyfile(MD_PATH, md)
        g, eng = self.make(auto=1)
        g.pool = Pool(md, os.path.join(tmp, "state.json"))          # 用名单文件的副本，不改动仓库里的文件
        g.generator = {"enabled": True, "cooldown_s": 0, "timeout_s": 60, "binary": "/nonexistent",
                       "script": script}
        with mock.patch("farron.available_tests", return_value={"sdc_fuzzing_new"}), \
                mock.patch.dict(os.environ, {"FAKE_POOL_MD": md}):
            for _t in range(3):
                g.step(60.0)
            # 每一步运行完一项就启动下一项：先是 NEON 类（本机没有 SVE），按名单顺序
            self.assertEqual([c[0] for c in eng.calls], ["movbe_dump_probe_x", "movbe_dump"])
            g.next_item()                                                      # 先建立本轮的计划
            g.plan_pos = len(g.plan)                                          # 假装这一轮的计划已经走完
            eng.calls.clear()
            self.assertIsNone(g.next_item())
            self.assertIsNotNone(g.generation)                                  # 开始统计 panic 记录
            self.assertEqual(g.generation["phase"], "count")
            g.generation["proc"].wait(timeout=10)
            g.step(60.0)                                                        # 记录够数 → 开始生成
            self.assertEqual(g.generation["phase"], "generate")
            g.generation["proc"].wait(timeout=10)                                # 等这个模拟的生成程序结束
            g.step(60.0)
        self.assertIsNone(g.generation)
        self.assertIn("sdc_fuzzing_new", g.pool.adapt)               # 写进 adapt 名单的生成用例
        self.assertEqual(g.pool.round_plan(g.isa)[-1], ("adapt 系列", "*", "sdc_fuzzing_new"))

    def test_generation_needs_enough_panic_records(self):
        # panic 记录不到 generate_min_panics 条 → 统计之后不运行 sdc-fuzzing，继续巡逻
        import unittest.mock as mock
        tmp = tempfile.mkdtemp(prefix="farron_fewpanics_")
        script = os.path.join(tmp, "fake_sdc_fuzzing")
        with open(script, "w") as handle:
            handle.write(FAKE_SDC_FUZZING % (1, 0))                            # panic 记录只有 1 条
        messages = []
        g, _eng = self.make(auto=1)
        g.log_fn = messages.append
        g.generator = {"enabled": True, "cooldown_s": 0, "timeout_s": 60, "binary": "/nonexistent",
                       "script": script, "min_panics": 2}
        with mock.patch("farron.available_tests", return_value={"sdc_fuzzing_new"}):
            g.start_generation()
            self.assertEqual(g.generation["phase"], "count")
            g.generation["proc"].wait(timeout=10)
            g.step(60.0)
        self.assertIsNone(g.generation)                                         # 没有进入生成步骤
        self.assertFalse(any("generated.marker" in fs for _r, _d, fs in os.walk(tmp)))   # 没有进入生成步骤
        self.assertTrue(any("panic 记录少于 2 条" in m for m in messages))
        self.assertEqual(g.last_generation_time, 0.0)                           # 不算一次生成，下一轮还会再判断

    def test_generation_count_failure_skips_generation(self):
        # 统计步骤没有写出结果 → 这次不生成，并写明原因
        tmp = tempfile.mkdtemp(prefix="farron_countfail_")
        script = os.path.join(tmp, "fake_sdc_fuzzing")
        with open(script, "w") as handle:
            handle.write("import sys\nsys.exit(3)\n")
        messages = []
        g, _eng = self.make(auto=1)
        g.log_fn = messages.append
        g.generator = {"enabled": True, "cooldown_s": 0, "timeout_s": 60, "binary": "/nonexistent",
                       "script": script}
        g.start_generation()
        g.generation["proc"].wait(timeout=10)
        g.step(60.0)
        self.assertIsNone(g.generation)
        self.assertTrue(any("统计 panic 记录没有成功" in m and "3" in m for m in messages))

    def test_read_panic_count(self):
        tmp = tempfile.mkdtemp(prefix="farron_summary_")
        path = os.path.join(tmp, "summary.json")
        with open(path, "w") as handle:
            handle.write('{"census": {"fatal": {"total": 7}, "survivable": {"total": 31}, "other": {"total": 4}}}')
        self.assertEqual(read_panic_count(path), {"total": 38, "fatal": 7, "survivable": 31})
        with open(path, "w") as handle:
            handle.write('{"records": []}')
        self.assertIsNone(read_panic_count(path))                               # 缺少统计信息
        self.assertIsNone(read_panic_count(os.path.join(tmp, "missing.json")))  # 文件不存在

    def test_generation_is_skipped_when_disabled_or_too_soon(self):
        g, _eng = self.make(auto=1)
        self.assertIsNone(g.start_generation())                                 # 没有配置：不生成
        g.generator = {"enabled": False, "cooldown_s": 0, "timeout_s": 60, "binary": "x"}
        g.start_generation()
        self.assertIsNone(g.generation)                                         # 关闭：不生成
        g.generator = {"enabled": True, "cooldown_s": 3600, "timeout_s": 60, "binary": "x"}
        g.last_generation_time = time.time() - 10
        g.start_generation()
        self.assertIsNone(g.generation)                                         # 距上次生成不到一小时：不生成

    def test_derating_pauses_and_resumes(self):
        g, eng = self.make(auto=999)      # 测试永不完成
        for t in [60.0] * 20:             # 预填足量冷样本：后续 5 个热样本保持少数派，不触发边界自适应
            g.step(t)
        self.assertTrue(eng.busy)
        n = len(eng.calls)
        for t in [75.0] * 5:              # tail>70 降载（少数派不过半：窗口 36 只填 8 个）
            g.step(t)
        self.assertEqual(len(eng.calls), n)          # 不新增
        self.assertFalse(eng.busy)                   # 当前负载被终止
        self.assertTrue(g.last_decision.derating)
        self.assertTrue(os.path.exists(os.path.join(g.state_dir, "derating.flag")))
        for t in [65.0] * 2:
            g.step(t)
        self.assertFalse(g.last_decision.derating)   # 回落解除
        self.assertFalse(os.path.exists(os.path.join(g.state_dir, "derating.flag")))
        self.assertGreater(len(eng.calls), n)        # 恢复调度


class LogScanTest(unittest.TestCase):
    def test_dmesg_cpu_extraction(self):
        """vmcore-dmesg：计全部 'CPU: N' 行；'CPU: All CPU(s)' 自然排除；时间戳前缀不干扰。"""
        text = ("[    0.145560] CPU: All CPU(s) started at EL2\n"
                "[430816.863853] Internal error: Oops: 0000000096000004 [#1] SMP\n"
                "[430816.863900] CPU: 122 PID: 1395189 Comm: movbe_dump_prob Kdump: loaded\n"
                "[430817.010000] CPU: 122 PID: 2 Comm: kworker/122:1\n")
        self.assertEqual(extract_cpu_counts(text), {122: 2})

    def test_journal_oops_block_attribution(self):
        """journal：Oops 块后 10 行内首现 CPU: N 记直接归因；segfault 记 (comm,pid)；MCE 计数。"""
        lines = [
            "Oct 25 10:00:00 h kernel: Internal error: Oops: 0000 [#1] SMP",
            "Oct 25 10:00:00 h kernel: Modules linked in: x y z",
            "Oct 25 10:00:00 h kernel: CPU: 122 PID: 5 Comm: probe Not tainted 6.6.0",
            "Oct 25 10:00:01 h kernel: myapp[99]: segfault at 0 ip 000004 error 4 in myapp",
            "Oct 25 10:00:02 h kernel: mce: [Hardware Error]: Machine check events logged",
        ]
        r = scan_lines(lines)
        self.assertEqual(r["direct"], {122: 1})
        self.assertEqual(r["segfaults"], [("myapp", 99)])
        self.assertEqual(r["mce"], 1)

    def test_journal_standalone_cpu_line_not_attributed(self):
        """journal 中孤立 'CPU: N' 行（非 Oops 块）不归因，防随机行误报。"""
        r = scan_lines(["Oct 25 10:00:00 h kernel: CPU: 3 PID: 1 Comm: init"])
        self.assertEqual(r["direct"], {})

    def test_cmdline_panic_false_positive_avoided(self):
        """内核 cmdline 回显行（含 panic=30）不算 Oops。"""
        r = scan_lines(["Oct 19 12:13:36 h kernel: Kernel command line: BOOT_IMAGE=... ro panic=30"])
        self.assertEqual(r["direct"], {})


class DeliveryTest(unittest.TestCase):
    """随仓库分发时要保证的三件事：程序路径不依赖当前工作目录；用例名单会与 sdcshield 核对；
    转储目录没有配置时不扫描。"""

    def test_binary_path_is_resolved_against_the_repository_root(self):
        # 以前 sdcshield 的位置相对当前工作目录，换一个目录启动就找不到程序
        conf = configparser.ConfigParser()
        conf["farron"] = {"sdcshield": "builddir/sdcshield"}
        self.assertEqual(resolve_binary(conf), os.path.join(REPO_ROOT, "builddir", "sdcshield"))
        conf["farron"]["sdcshield"] = "/opt/sdc/bin/sdcshield"
        self.assertEqual(resolve_binary(conf), "/opt/sdc/bin/sdcshield")

    def test_pool_entries_missing_from_sdcshield_are_skipped(self):
        # 名单里有本机不能运行的用例时：报告出来并跳过，其余照常使用
        tmp = tempfile.mkdtemp()
        g = Guardian(FakeEngine(), Pool(MD_PATH, os.path.join(tmp, "state.json")), CoreStateManager(4),
                     TempController(), Scheduler(), log_fn=lambda _m: None, state_dir=tmp)
        g.pool.active, g.pool.adapt, g.pool.basic = [("movbe_sve", "sve"), ("no_such_test", "neon")], ["no_such_adapt"], ["mrn_nuke_sve"]
        messages = []
        g.log = messages.append
        import unittest.mock as mock
        with mock.patch("farron.available_tests", return_value={"movbe_sve", "mrn_nuke_sve"}):
            check_pool(g, "/nonexistent/sdcshield")
        self.assertEqual(g.pool.active, [("movbe_sve", "sve")])
        self.assertEqual((g.pool.adapt, g.pool.basic), ([], ["mrn_nuke_sve"]))
        self.assertTrue(any("no_such_test" in m and "no_such_adapt" in m for m in messages), messages)

    def test_pool_path_is_resolved_against_the_farron_directory(self):
        # 配置里的用例名单写的是相对 farron/ 的路径，从仓库根目录启动时也要找得到
        import configparser
        conf = configparser.ConfigParser()
        conf["farron"] = {"pool_md": "Testcase_Pool.md", "total_cores": "4"}
        old_cwd = os.getcwd()
        try:
            os.chdir(REPO_ROOT)                      # 从仓库根目录启动
            g = build_guardian(conf, FakeEngine(), tempfile.mkdtemp())
        finally:
            os.chdir(old_cwd)
        self.assertEqual(g.pool.md_path, os.path.join(REPO_ROOT, "farron", "Testcase_Pool.md"))

    def test_engine_waits_for_the_run_to_finish_so_the_failing_core_is_known(self):
        # 报错信号先出现，报错的核要到收尾时才写进结果文件。引擎发现信号后要让这次运行自己结束，
        # 再读取结果；一看到信号就结束进程，就不知道该隔离哪个核
        out_dir = tempfile.mkdtemp()
        script = os.path.join(out_dir, "fake_sdcshield")
        with open(script, "w") as handle:
            handle.write("#!/bin/sh\n"
                         "out=\"\"\n"
                         "while [ $# -gt 0 ]; do if [ \"$1\" = \"-o\" ]; then out=$2; shift; fi; shift; done\n"
                         "echo 'exit: fail' > \"$out\"\n"
                         "sleep 3\n"
                         "printf 'tests:\\n  threads:\\n  - thread: 0\\n    id: { logical: 5 }\\n"
                         "    state: failed\\n' >> \"$out\"\n")
        os.chmod(script, 0o755)
        engine = TestEngine(script, os.path.join(out_dir, "runs"), grace_seconds=20)
        engine.launch("some_test", "5,6,7", 1000, tag="t")
        deadline = time.time() + 15
        result = None
        while result is None and time.time() < deadline:
            time.sleep(0.5)
            result = engine.poll()
        self.assertIsNotNone(result)
        self.assertTrue(result.detected)
        self.assertEqual(result.failed_cores, [5])

    def test_failed_cores_use_the_processor_number_not_the_thread_index(self):
        # 结果文件的真实写法（交付版 sdcshield，用 --cpuset=5,6,7,8 运行）：报错的是 thread 0，处理器编号是 5。
        # 编号一栏按宽度对齐，冒号后面的空格数不固定（127 个核时写成 logical:   0）
        # 只取线程序号会把报错算到 0 号核头上
        yaml = ("tests:\n  threads:\n  - thread: main\n    messages: []\n"
                "  - thread: 0\n    id: { logical:   5, package: 0, numa_node: 0, core: 2 }\n"
                "    state: failed\n    time-to-fail: 3.8\n"
                "  - thread: 1\n    id: { logical: 6, package: 0 }\n    loop-count: 8\n")
        with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as handle:
            handle.write(yaml)
            path = handle.name
        self.addCleanup(os.remove, path)
        self.assertEqual(TestEngine.parse_failed_cores(path), [5])

    def test_failed_cores_are_listed_once(self):
        # 用例重试了三次都失败：同一个核在结果文件里出现三次，只报一次
        block = ("  - thread: {}\n    id: {{ logical: {}, package: 0 }}\n    state: failed\n"
                 "    time-to-fail: 1.0\n")
        with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as handle:
            handle.write("tests:\n  threads:\n" + block.format(0, 0) * 3 + block.format(1, 9))
            path = handle.name
        self.addCleanup(os.remove, path)
        self.assertEqual(TestEngine.parse_failed_cores(path), [0, 9])

    def test_vmcore_scan_is_skipped_when_no_directory_is_configured(self):
        self.assertEqual(logscan.scan_dmesg_files(""), ({}, 0))

    def test_example_config_contains_no_password(self):
        # 配置示例会随仓库分发，里面不能有口令
        with open(os.path.join(REPO_ROOT, "farron", "farron.conf.example"), encoding="utf-8") as handle:
            text = handle.read()
        self.assertNotIn("sudo_password", text)
        self.assertNotRegex(text, r"(?i)password\s*=")


if __name__ == "__main__":
    unittest.main(verbosity=2)
