import gzip
import lzma
import pathlib
import tempfile
import unittest

from scripts.find_error import logfiles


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


if __name__ == "__main__":
    unittest.main()
