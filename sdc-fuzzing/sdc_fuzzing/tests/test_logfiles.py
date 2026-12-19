import gzip
import lzma
import os
import pathlib
import tempfile
import unittest

from sdc_fuzzing import logfiles


class ReadTextTest(unittest.TestCase):
    def test_plain(self):
        p = pathlib.Path(tempfile.mkdtemp()) / "dmesg.txt"
        p.write_text("[   1.0] hello\n", encoding="utf-8")
        self.assertEqual(logfiles.read_text(p), "[   1.0] hello\n")

    def test_gzip_and_xz(self):
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "a.log.gz").write_bytes(gzip.compress(b"gz\n"))
        (d / "b.log.xz").write_bytes(lzma.compress(b"xz\n"))
        self.assertEqual(logfiles.read_text(d / "a.log.gz"), "gz\n")
        self.assertEqual(logfiles.read_text(d / "b.log.xz"), "xz\n")

    def test_unsupported_and_missing(self):
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "c.log.zst").write_bytes(b"x")
        with self.assertRaisesRegex(logfiles.FindErrorError, "不支持的压缩格式"):
            logfiles.read_text(d / "c.log.zst")
        with self.assertRaisesRegex(logfiles.FindErrorError, "nope.log"):
            logfiles.read_text(d / "nope.log")

    def test_unreadable_file_is_a_reportable_error(self):
        # 没有 root 时，有些转储日志无权读取：必须变成可报告的错误，而不是崩溃
        p = pathlib.Path(tempfile.mkdtemp()) / "root-only.txt"
        p.write_text("x\n")
        p.chmod(0o000)
        self.addCleanup(p.chmod, 0o644)
        if os.access(p, os.R_OK):
            self.skipTest("当前用户是 root，无法模拟无权读取")
        with self.assertRaisesRegex(logfiles.FindErrorError, "无法读取") as caught:
            logfiles.read_text(p)
        self.assertIn("没有权限", str(caught.exception))       # 程序据此在屏幕上提示需要 root 权限


if __name__ == "__main__":
    unittest.main()
