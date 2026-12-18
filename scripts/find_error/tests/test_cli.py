import contextlib
import io
import pathlib
import subprocess
import sys
import tempfile
import unittest

from scripts.find_error import find_error


class CliTest(unittest.TestCase):
    def test_help(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = find_error.main(["--help"])
        self.assertEqual(rc, 0)
        for opt in ("--stage", "--kdump-dir", "--messages", "--vmlinux", "--repo", "--out"):
            self.assertIn(opt, out.getvalue())


class AnalyzeStageTest(unittest.TestCase):
    def _run(self, d, *extra):
        empty = d / "empty"
        empty.mkdir(exist_ok=True)
        (d / "empty.log").write_text("")
        # 给出 --kdump-dir 和 --messages 后不再扫描本机的真实日志，测试结果不随机器变化
        return find_error.main(["--kdump-dir", str(empty), "--messages", str(d / "empty.log"),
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
        self.assertIn("find_error_", text)
        self.assertIn("V1", text)
        generated_dir = d / "tests" / "cpu" / "find_error"
        self.assertFalse(generated_dir.exists() and list(generated_dir.glob("*.cpp")))

    def test_script_entry_point_runs(self):
        # README 教用户的启动方式：按脚本直接运行，不依赖当前目录
        script = pathlib.Path(__file__).resolve().parents[1] / "find_error.py"
        proc = subprocess.run([sys.executable, str(script), "--help"], capture_output=True, text=True,
                              cwd=tempfile.mkdtemp())
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("--stage", proc.stdout)


if __name__ == "__main__":
    unittest.main()
