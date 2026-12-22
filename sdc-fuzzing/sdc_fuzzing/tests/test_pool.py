import pathlib
import tempfile
import unittest

from sdc_fuzzing import detect, pool

SAMPLE = """# 用例分级名单

## 附二：adapt 系列（机器可读名单）

```
adaptive_ldp_stp
adaptive_mem_sdc
```

## 附三：没有列入的用例

说明文字。
"""


def result(test_id, verdict, fails=0, runs=0, seconds=0):
    return detect.DetectResult(test_id=test_id, fails=fails, runs=runs, seconds=seconds, verdict=verdict)


class AddProvenTest(unittest.TestCase):
    def setUp(self):
        self.d = pathlib.Path(tempfile.mkdtemp())
        (self.d / "farron").mkdir()
        self.path = self.d / "farron" / "Testcase_Pool.md"
        self.path.write_text(SAMPLE, encoding="utf-8")

    def adapt_names(self):
        return pool._adapt_block(self.path.read_text(encoding="utf-8")).group(1).split()

    def test_only_effective_tests_are_added_once(self):
        added = pool.add_proven(self.d, [result("sdc_fuzzing_a", "有效", 5, 5, 83),
                                         result("sdc_fuzzing_b", "未达标", 1, 9, 300)], "2026-12-22")
        self.assertEqual(added, ["sdc_fuzzing_a"])
        self.assertEqual(self.adapt_names(), ["adaptive_ldp_stp", "adaptive_mem_sdc", "sdc_fuzzing_a"])
        text = self.path.read_text(encoding="utf-8")
        self.assertIn("| `sdc_fuzzing_a` | 2026-12-22 | 5 | 5 | 83 |", text)
        self.assertNotIn("sdc_fuzzing_b", text)
        # 再运行一次：已经在名单里，不重复写入；记录表更新为最新的结果，仍然只有一行
        self.assertEqual(pool.add_proven(self.d, [result("sdc_fuzzing_a", "有效", 7, 7, 40)], "2026-12-23"), [])
        self.assertEqual(self.adapt_names().count("sdc_fuzzing_a"), 1)
        self.assertIn("| `sdc_fuzzing_a` | 2026-12-23 | 7 | 7 | 40 |", self.path.read_text(encoding="utf-8"))
        self.assertNotIn("2026-12-22", self.path.read_text(encoding="utf-8"))

    def test_nothing_effective_leaves_the_file_unchanged(self):
        before = self.path.read_text(encoding="utf-8")
        self.assertEqual(pool.add_proven(self.d, [result("sdc_fuzzing_b", "未达标", 1)], "2026-12-22"), [])
        self.assertEqual(self.path.read_text(encoding="utf-8"), before)

    def test_missing_block_is_reported(self):
        self.path.write_text("没有名单的文件\n", encoding="utf-8")
        with self.assertRaises(ValueError):
            pool.add_proven(self.d, [result("sdc_fuzzing_a", "有效", 3)], "2026-12-22")
        (self.d / "farron" / "Testcase_Pool.md").unlink()
        with self.assertRaises(OSError):
            pool.add_proven(self.d, [result("sdc_fuzzing_a", "有效", 3)], "2026-12-22")

    def test_real_pool_file_is_recognised(self):
        real = pathlib.Path(__file__).resolve().parents[3] / "farron" / "Testcase_Pool.md"
        names = pool._adapt_block(real.read_text(encoding="utf-8")).group(1).split()
        self.assertIn("adaptive_ldp_stp", names)
        self.assertNotIn("sdc_fuzzing_", " ".join(names))
