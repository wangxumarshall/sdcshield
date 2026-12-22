import pathlib
import tempfile
import unittest

from sdc_fuzzing import detect

FAKE_BINARY = """
import os, sys
out = sys.argv[sys.argv.index("-o") + 1]
counter = os.environ.get("FAKE_COUNTER")
count = 0
if counter and os.path.exists(counter):
    count = int(open(counter).read())
count += 1
if counter:
    open(counter, "w").write(str(count))
with open(sys.argv[sys.argv.index("--log") + 1], "a") as handle:
    handle.write(" ".join(sys.argv) + "\\n")
mode = os.environ["FAKE_MODE"]
limit = int(os.environ.get("FAKE_FAIL_TIMES", "99"))
if mode == "fail" and count <= limit:
    with open(out, "w") as handle:
        handle.write("- { test: t, result: fail, repeats-of: earlier entry }\\nexit: fail\\n")
    sys.exit(1)
if mode == "skip":
    with open(out, "w") as handle:
        handle.write("- { test: t, result: skip }\\nexit: pass\\n")
    sys.exit(0)
if mode == "killed":
    sys.exit(124)
with open(out, "w") as handle:
    handle.write("- { test: t, result: pass }\\nexit: pass\\n")
"""


class ClassifyRunTest(unittest.TestCase):
    def write(self, text):
        path = pathlib.Path(tempfile.mkdtemp()) / "run.yaml"
        path.write_text(text, encoding="utf-8")
        return path

    def test_fail_crash_skip_pass_and_incomplete(self):
        self.assertEqual(detect.classify_run(self.write("tests:\n- test: t\n  result: fail\n"), 1), "fail")
        self.assertEqual(detect.classify_run(self.write("- { test: t, result: crash }\nexit: crash\n"), 1), "fail")
        self.assertEqual(detect.classify_run(self.write("- { test: t, result: skip }\nexit: pass\n"), 0), "skip")
        self.assertEqual(detect.classify_run(self.write("- { test: t, result: pass }\nexit: pass\n"), 0), "pass")
        # 只有注释里的 result 行不算报错；退出码不是 0 而又没有结果记录，算没有留下完整的结果
        self.assertEqual(detect.classify_run(self.write("# - { test: t, result: crash, repeats: 1 }\nexit: pass\n"), 0),
                         "pass")
        self.assertEqual(detect.classify_run(self.write("tests:\n"), 1), "incomplete")
        self.assertEqual(detect.classify_run(pathlib.Path(tempfile.mkdtemp()) / "missing.yaml", 124), "incomplete")


class RunWindowTest(unittest.TestCase):
    def setUp(self):
        import os
        self.d = pathlib.Path(tempfile.mkdtemp())
        self.binary = self.d / "sdcshield"
        self.binary.write_text("#!/usr/bin/env python3\n" + FAKE_BINARY, encoding="utf-8")
        self.binary.chmod(0o755)
        self.counter = self.d / "count"
        self.log = self.d / "calls.txt"

    def run_window(self, mode, fail_times="99", **kwargs):
        import subprocess
        real_popen = subprocess.Popen

        def popen(argv, **options):
            return real_popen([*argv, "--log", str(self.log)], **options)

        import unittest.mock as mock
        with mock.patch.dict(os.environ, {"FAKE_MODE": mode, "FAKE_COUNTER": str(self.counter),
                                           "FAKE_FAIL_TIMES": fail_times}), \
                mock.patch("sdc_fuzzing.detect.subprocess.Popen", side_effect=popen):
            return detect.run_window(self.binary, "t", out_dir=self.d / "out", **kwargs)

    def test_enough_fails_is_effective(self):
        result = self.run_window("fail", fail_times="5")
        self.assertEqual((result.verdict, result.fails, result.runs), ("有效", 3, 3))     # 报错 3 次就提前结束

    def test_too_few_fails_does_not_qualify(self):
        result = self.run_window("fail", fail_times="2")
        self.assertEqual((result.verdict, result.fails, result.runs), ("未达标", 2, 3))   # 第 3 次运行没有报错

    def test_passing_test_runs_once(self):
        result = self.run_window("pass")
        self.assertEqual((result.verdict, result.fails, result.runs), ("未达标", 0, 1))

    def test_first_fail_can_be_enough(self):
        result = self.run_window("fail", fail_times="99", min_fails=1)
        self.assertEqual((result.verdict, result.fails, result.runs), ("有效", 1, 1))

    def test_skipped_and_killed_runs(self):
        result = self.run_window("skip")
        self.assertEqual(result.verdict, "未达标")
        self.assertIn("被跳过", result.detail)
        result = self.run_window("killed")
        self.assertEqual((result.verdict, result.fails, result.runs), ("未达标", 0, 1))
        self.assertIn("完整的结果", result.detail)

    def test_each_run_never_exceeds_the_window(self):
        self.run_window("pass", window_s=20)
        for line in self.log.read_text(encoding="utf-8").splitlines():
            self.assertLessEqual(int(line.split(" -t ")[1].split()[0]), 20000)
        self.assertLessEqual(self.run_window("pass", window_s=3).seconds, 60)

    def test_binary_that_cannot_start(self):
        result = detect.run_window(self.d / "missing", "t", out_dir=self.d / "out2")
        self.assertEqual(result.verdict, "未完成")
        self.assertIn("无法运行", result.detail)


import os
