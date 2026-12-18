import pathlib
import tempfile
import unittest

from scripts.find_error import analyze, census, records, report

FX = pathlib.Path(__file__).parent / "fixtures"
HEADER = "| 序号 | 来源文件 | 类型 | CPU | 进程 | 出错位置 | 出错地址形态 | 读写 | 嫌疑指令 | 分类 | 用例名 |"


class ReportTest(unittest.TestCase):
    def test_writes_three_files(self):
        text = (FX / "oops_block.txt").read_text() + (FX / "spurious_block.txt").read_text()
        rs = records.parse(text, pathlib.Path("d"))
        censuses = {"fault": census.census(rs), "other": census.census(rs, kinds=(records.RecKind.OTHER_WARN,))}
        analyses = [analyze.analyze_record(r, None) for r in rs]
        out = pathlib.Path(tempfile.mkdtemp())
        report.write_analysis(out, rs, censuses, analyses, ["警告一"])
        text = (out / "analysis.md").read_text(encoding="utf-8")
        self.assertIn(HEADER, text)
        self.assertIn("find_busiest_group+0x140/0xb60", text)
        self.assertIn("__memcpy+0x80/0x240", text)
        self.assertIn("致命记录", text)
        self.assertIn("可幸存记录", text)
        census_text = (out / "census.md").read_text(encoding="utf-8")
        self.assertIn("读取失败", census_text)
        self.assertIn("警告一", census_text)
        self.assertTrue((out / "summary.json").exists())

    def test_incomplete_fatal_record_is_labelled(self):
        rs = records.parse("Internal error: Oops: 0000000096000007 [#1] SMP\nModules linked in: x\n",
                           pathlib.Path("d"))
        out = pathlib.Path(tempfile.mkdtemp())
        report.write_analysis(out, rs, {}, [], [])
        self.assertIn("致命记录（不完整）", (out / "analysis.md").read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
