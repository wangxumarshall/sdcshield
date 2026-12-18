import contextlib
import io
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


if __name__ == "__main__":
    unittest.main()
