import contextlib
import io
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

from sdc_fuzzing import cli as sdc_fuzzing


class CliTest(unittest.TestCase):
    def test_help(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = sdc_fuzzing.main(["--help"])
        self.assertEqual(rc, 0)
        for opt in ("--stage", "--kdump-dir", "--messages", "--vmlinux", "--repo", "--out"):
            self.assertIn(opt, out.getvalue())


class AnalyzeStageTest(unittest.TestCase):
    def _run(self, d, *extra):
        empty = d / "empty"
        empty.mkdir(exist_ok=True)
        (d / "empty.log").write_text("")
        # 给出 --kdump-dir 和 --messages 后不再扫描本机的真实日志，测试结果不随机器变化
        return sdc_fuzzing.main(["--kdump-dir", str(empty), "--messages", str(d / "empty.log"),
                                "--repo", str(d), *extra])

    def test_stage_analyze_on_fixtures(self):
        d = pathlib.Path(tempfile.mkdtemp())
        fixture = pathlib.Path(__file__).parent / "fixtures" / "oops_block.txt"
        (d / "dmesg.txt").write_text(fixture.read_text())
        out = d / "out"
        rc = self._run(d, "--input", str(d / "dmesg.txt"), "--out", str(out), "--stage", "analyze")
        self.assertEqual(rc, 0)
        self.assertIn("致命记录", (out / "census.md").read_text(encoding="utf-8"))

    def test_unreadable_input_is_reported_not_fatal(self):
        d = pathlib.Path(tempfile.mkdtemp())
        rc = self._run(d, "--input", str(d / "missing.log"), "--out", str(d / "out"),
                       "--stage", "analyze")
        self.assertEqual(rc, 0)
        self.assertIn("missing.log", (d / "out" / "census.md").read_text(encoding="utf-8"))

    def test_unreadable_files_are_summarised_on_screen(self):
        # 0104 上普通用户读不了 25 份转储日志和 12 个内核日志：原来只写进 census.md，
        # 屏幕上只显示“收集到 4 条记录”，用户不知道还有更多记录没有收集
        if os.geteuid() == 0:
            self.skipTest("root 可以读任何文件，无法模拟无权读取")
        d = pathlib.Path(tempfile.mkdtemp())
        dump = d / "127.0.0.1-2026-11-26-22:14:09"
        dump.mkdir()
        locked = dump / "vmcore-dmesg.txt"
        locked.write_text("x\n")
        locked.chmod(0o000)
        self.addCleanup(locked.chmod, 0o644)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self._run(d, "--kdump-dir", str(dump), "--out", str(d / "out"), "--stage", "analyze")
        self.assertEqual(rc, 0)
        self.assertIn("有 1 个文件没有权限读取", out.getvalue())
        self.assertIn("sudo", out.getvalue())

    def test_input_directory_is_scanned(self):
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "logs").mkdir()
        fixture = pathlib.Path(__file__).parent / "fixtures" / "spurious_block.txt"
        (d / "logs" / "x-vmcore-dmesg.txt").write_text(fixture.read_text())
        out = d / "out"
        rc = self._run(d, "--input", str(d / "logs"), "--out", str(out), "--stage", "analyze")
        self.assertEqual(rc, 0)
        self.assertIn("| 可幸存记录 | 1 |", (out / "census.md").read_text(encoding="utf-8"))
        self.assertNotIn(str(d / "logs"), (out / "census.md").read_text(encoding="utf-8"))


    def test_stage_all_without_build_reports_failure(self):
        d = pathlib.Path(tempfile.mkdtemp())
        fixture = pathlib.Path(__file__).parent / "fixtures" / "spurious_block.txt"
        (d / "dmesg.txt").write_text(fixture.read_text())
        out = d / "out"
        rc = self._run(d, "--input", str(d / "dmesg.txt"), "--out", str(out), "--stage", "all")
        self.assertEqual(rc, 0)
        text = (out / "generation.md").read_text(encoding="utf-8")
        self.assertIn("sdc_fuzzing_", text)
        self.assertIn("V1", text)
        generated_dir = d / "tests" / "cpu" / "sdc_fuzzing"
        self.assertFalse(generated_dir.exists() and list(generated_dir.glob("*.cpp")))

    def test_stale_generated_files_are_removed_when_nothing_is_generated(self):
        # 这次的输入里一个用例也生成不了：以前生成的旧文件同样要清掉，否则它们还留在构建里
        d = pathlib.Path(tempfile.mkdtemp())
        generated = d / "tests" / "cpu" / "sdc_fuzzing"
        generated.mkdir(parents=True)
        stale = generated / "sdc_fuzzing_deadbeef.cpp"
        stale.write_text("// 由 sdc-fuzzing 自动生成，请勿手工修改\n", encoding="utf-8")
        (generated / "meson.build").write_text("sdc_fuzzing_sources = files('sdc_fuzzing_deadbeef.cpp')\n",
                                               encoding="utf-8")
        out = d / "out"
        rc = self._run(d, "--input", str(d / "empty.log"), "--out", str(out), "--stage", "all")
        self.assertEqual(rc, 0)
        self.assertFalse(stale.exists())
        self.assertNotIn("deadbeef", (generated / "meson.build").read_text(encoding="utf-8"))

    def test_pressure_knobs_out_of_range_are_refused(self):
        # --stores 过大时压力模块的写入会超出比较缓冲区；命令行上直接拒绝
        for value in ("480", "0", "-1", "abc"):
            with contextlib.redirect_stderr(io.StringIO()):
                rc = self._run(pathlib.Path(tempfile.mkdtemp()), "--stores", value, "--stage", "analyze")
            self.assertEqual(rc, 2, value)

    @unittest.skipIf(os.geteuid() == 0, "root 不受目录权限限制")
    def test_unreadable_input_subdirectory_is_reported_on_screen(self):
        # --input 给的目录能读，但下面有一个子目录进不去：屏幕上要提示，否则分析结果不全而无人知道
        d = pathlib.Path(tempfile.mkdtemp())
        locked = d / "locked"
        locked.mkdir()
        locked.chmod(0o000)
        self.addCleanup(locked.chmod, 0o755)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = self._run(d, "--input", str(d), "--out", str(d / "out"), "--stage", "analyze")
        self.assertEqual(rc, 0)
        self.assertIn("1 个目录没有权限进入", out.getvalue())

    def test_failed_test_is_deleted_and_passing_test_kept(self):
        # 两个制造入口型用例：先遇到的（futex）验证通过，后遇到的（读文件）验证失败。
        # 必须删掉失败那个的源文件、保留通过那个，构建脚本里只剩通过的用例。
        # 用例名排序后与记录顺序不同，不能按位置把用例和文件对应起来。
        from unittest import mock
        from sdc_fuzzing import verify
        d = pathlib.Path(tempfile.mkdtemp())
        fixture = (pathlib.Path(__file__).parent / "fixtures" / "spurious_block.txt").read_text()
        futex = fixture.replace("show_interrupts+0x1d4/0x498", "do_futex+0xec/0x1a0") \
                       .replace("__arm64_sys_read+0x24/0x38", "__arm64_sys_futex+0x80/0x198") \
                       .replace("[ 104485.", "[ 104475.")
        (d / "dmesg.txt").write_text(futex + fixture)
        seen = []

        def fake_gates(repo, spec, **kwargs):
            ok = spec.evidence == "ctx_switches"
            seen.append((spec.test_id, spec.evidence, ok))
            return [verify.GateResult("V1", ok, "fake")]
        with mock.patch.object(verify, "run_gates", fake_gates), \
                mock.patch.object(sdc_fuzzing, "_reconfigure", lambda repo: None):
            rc = self._run(d, "--input", str(d / "dmesg.txt"), "--out", str(d / "out"), "--stage", "all")
        self.assertEqual(rc, 0)
        self.assertEqual(len(seen), 2)
        generated_dir = d / "tests" / "cpu" / "sdc_fuzzing"
        kept = sorted(p.name for p in generated_dir.glob("*.cpp"))
        passing = next(test_id for test_id, _, ok in seen if ok)
        failing = next(test_id for test_id, _, ok in seen if not ok)
        self.assertEqual(kept, [passing + ".cpp"])
        self.assertNotIn(failing, (generated_dir / "meson.build").read_text(encoding="utf-8"))
        text = (d / "out" / "generation.md").read_text(encoding="utf-8")
        self.assertIn("| " + failing + " |", text)
        self.assertIn("| " + passing + " |", text)

    def test_script_entry_point_runs(self):
        # README 教用户的启动方式：按脚本直接运行，不依赖当前目录
        script = pathlib.Path(__file__).resolve().parents[2] / "sdc-fuzzing"
        proc = subprocess.run([sys.executable, str(script), "--help"], capture_output=True, text=True,
                              cwd=tempfile.mkdtemp())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("--stage", proc.stdout)


if __name__ == "__main__":
    unittest.main()


class GenerationGateTest(unittest.TestCase):
    """嫌疑指令序列生成两个版本；只有检出测试里有效的那个才写进 adapt 名单。"""

    def test_two_versions_are_generated_and_only_the_proven_one_joins_the_pool(self):
        import unittest.mock as mock
        from types import SimpleNamespace
        from sdc_fuzzing import analyze, detect, kernel, pool, records, report, verify
        fixtures = pathlib.Path(__file__).parent / "fixtures"
        repo_root = pathlib.Path(__file__).resolve().parents[3]

        def fake_run(argv, timeout=120):
            return (fixtures / ("nm_sample.txt" if argv[0] == "nm" else "find_busiest_group.asm")).read_text()

        record = records.parse((fixtures / "oops_block.txt").read_text(), pathlib.Path("d"))[0]
        analysis = analyze.analyze_record(record, kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run))
        fault = SimpleNamespace(total=1, concentrated=True, top_cpu=179, top_ratio=1.0, by_cpu={179: 1})
        none = SimpleNamespace(total=0, concentrated=False, top_cpu=None, top_ratio=0.0, by_cpu={})
        censuses = {"fault": fault, "fatal": fault, "survivable": none, "other": none}

        d = pathlib.Path(tempfile.mkdtemp())
        (d / "farron").mkdir()
        pool_file = d / "farron" / "Testcase_Pool.md"
        pool_file.write_text((repo_root / "farron" / "Testcase_Pool.md").read_text(encoding="utf-8"), encoding="utf-8")
        out = d / "out"
        seen = []

        def fake_window(binary, test_id, window_s, min_fails, out_dir=None):
            text = (d / "tests" / "cpu" / "sdc_fuzzing" / f"{test_id}.cpp").read_text(encoding="utf-8")
            widened = "fe_vec" in text
            seen.append((test_id, widened, window_s, min_fails))
            # 16 字节读取的版本报错 3 次，有效；按内核原样的版本只报错 1 次，没有达标
            if widened:
                return detect.DetectResult(test_id=test_id, fails=3, runs=3, seconds=40, verdict="有效")
            return detect.DetectResult(test_id=test_id, fails=1, runs=9, seconds=300, verdict="未达标")

        gates = [verify.GateResult(f"V{number}", True, "") for number in range(1, 8)]
        with mock.patch("sdc_fuzzing.cli.run_collect", return_value=([record], [])), \
                mock.patch("sdc_fuzzing.cli.run_analyze", return_value=(censuses, [analysis], [])), \
                mock.patch("sdc_fuzzing.cli.verify.run_gates", return_value=gates), \
                mock.patch("sdc_fuzzing.detect.run_window", side_effect=fake_window), \
                contextlib.redirect_stdout(io.StringIO()):
            rc = sdc_fuzzing.main(["--repo", str(d), "--out", str(out), "--stage", "all"])
        self.assertEqual(rc, 0)
        self.assertEqual(sorted(widened for _test_id, widened, _window, _need in seen), [False, True])
        self.assertEqual({(window, need) for _test_id, _widened, window, need in seen}, {(300.0, 3)})
        widened_id = next(test_id for test_id, widened, _w, _n in seen if widened)
        plain_id = next(test_id for test_id, widened, _w, _n in seen if not widened)
        names = pool._adapt_block(pool_file.read_text(encoding="utf-8")).group(1).split()
        self.assertIn(widened_id, names)                  # 有效的用例写进了 adapt 名单
        self.assertNotIn(plain_id, names)                 # 没有达标的用例不进名单
        text = (out / "generation.md").read_text(encoding="utf-8")
        self.assertIn("有效：报错 3 次", text)
        self.assertIn("未达标：报错 1 次", text)
        self.assertIn("保留，已加入 adapt 名单", text)
        detected = json.loads((out / "detection.json").read_text(encoding="utf-8"))
        self.assertEqual(sorted(item["verdict"] for item in detected), ["有效", "未达标"])

    def test_detection_can_be_skipped_and_pool_update_refused(self):
        import unittest.mock as mock
        from types import SimpleNamespace
        from sdc_fuzzing import analyze, detect, kernel, records, verify
        fixtures = pathlib.Path(__file__).parent / "fixtures"

        def fake_run(argv, timeout=120):
            return (fixtures / ("nm_sample.txt" if argv[0] == "nm" else "find_busiest_group.asm")).read_text()

        record = records.parse((fixtures / "oops_block.txt").read_text(), pathlib.Path("d"))[0]
        analysis = analyze.analyze_record(record, kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run))
        fault = SimpleNamespace(total=1, concentrated=True, top_cpu=179, top_ratio=1.0, by_cpu={179: 1})
        none = SimpleNamespace(total=0, concentrated=False, top_cpu=None, top_ratio=0.0, by_cpu={})
        d = pathlib.Path(tempfile.mkdtemp())
        out = d / "out"
        gates = [verify.GateResult(f"V{number}", True, "") for number in range(1, 8)]
        with mock.patch("sdc_fuzzing.cli.run_collect", return_value=([record], [])), \
                mock.patch("sdc_fuzzing.cli.run_analyze",
                           return_value=({"fault": fault, "fatal": fault, "survivable": none, "other": none},
                                         [analysis], [])), \
                mock.patch("sdc_fuzzing.cli.verify.run_gates", return_value=gates), \
                mock.patch("sdc_fuzzing.detect.run_window",
                           return_value=detect.DetectResult(test_id="t", verdict="未达标")) as window, \
                contextlib.redirect_stdout(io.StringIO()):
            rc = sdc_fuzzing.main(["--repo", str(d), "--out", str(out), "--stage", "all", "--no-detect"])
            self.assertEqual(rc, 0)
            window.assert_not_called()                    # --no-detect：不做检出测试
            rc = sdc_fuzzing.main(["--repo", str(d), "--out", str(out), "--stage", "all",
                                   "--detect-min-fails", "5", "--detect-window", "30"])
            self.assertEqual(rc, 0)
            self.assertEqual({(call.kwargs["window_s"], call.kwargs["min_fails"])
                              for call in window.call_args_list}, {(30.0, 5)})

