import contextlib
import io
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
