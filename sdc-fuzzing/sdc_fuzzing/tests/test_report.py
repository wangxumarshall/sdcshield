import pathlib
import tempfile
import unittest

from sdc_fuzzing import analyze, census, kernel, records, report

FX = pathlib.Path(__file__).parent / "fixtures"


def fake_run(argv, timeout=120):
    if argv[0] == "nm":
        return (FX / "nm_sample.txt").read_text()
    return (FX / "find_busiest_group.asm").read_text()

HEADER = "| 序号 | 来源文件 | 类型 | CPU | 进程 | 出错位置 | 出错地址形态 | 读写 | 嫌疑指令 | 分类 | 用例名 |"


class DetailReportTest(unittest.TestCase):
    """逐条的备注、嫌疑指令、寄存器关系和指令窗口放在表格后面的单独一节里，不打断表格。"""

    def _analysis(self):
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        return analyze.analyze_record(
            records.parse((FX / "oops_block.txt").read_text(), pathlib.Path("d"))[0], k)

    def test_window_and_register_relations_are_listed_after_the_table(self):
        a = self._analysis()
        rec = a.record
        out = pathlib.Path(tempfile.mkdtemp())
        report.write_analysis(out, [rec], {}, [a], [])
        text = (out / "analysis.md").read_text(encoding="utf-8")
        table_rows = [line for line in text.splitlines() if line.startswith("|")]
        self.assertEqual(len(table_rows), 3)                  # 表头、分隔线、一行记录，中间没有别的内容
        self.assertIn("## 逐条备注", text)
        self.assertIn("出错地址 = x27 + 0x120", text)
        self.assertIn("x24 = x21 + 0x5350", text)
        self.assertIn("0xffff80008013ae3c: ldr x20, [x0, w25, sxtw #3]   ← 嫌疑指令    x20=0x0", text)
        self.assertIn("0xffff80008013ae48: ldr x23, [x27, #288]   ← 出错指令    x23=0x564 "
                      "x27=0xffffd77069c696c0", text)
        self.assertNotIn("ffff80008013ae08", text)             # 嫌疑指令之前的指令不在窗口里
        self.assertIn("嫌疑 1：x20 由装载指令", text)

    def test_dump_files_are_named_with_their_dump_directory(self):
        # 0104 上 25 个转储目录里各有一份 vmcore-dmesg.txt：只写文件名，分不清记录来自哪一次转储
        a = self._analysis()
        rec = a.record
        rec.source = pathlib.Path("/home/sdc/vmcore/127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt")
        out = pathlib.Path(tempfile.mkdtemp())
        report.write_analysis(out, [rec], {}, [a], [])
        text = (out / "analysis.md").read_text(encoding="utf-8")
        self.assertIn("| 127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt |", text)
        self.assertIn("### 第 1 条（127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt:", text)
        self.assertIn('"source": "127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt"',
                      (out / "summary.json").read_text(encoding="utf-8"))
        # 普通日志文件和用户给出的文件照旧只写文件名
        self.assertEqual(records.source_label(pathlib.Path("/var/log/messages-20260930")), "messages-20260930")
        self.assertEqual(records.source_label(pathlib.Path("/tmp/dmesg.txt")), "dmesg.txt")


class EscalationChainTest(unittest.TestCase):
    def _record(self, kind, cpu, ts):
        return records.Record(kind=kind, source=pathlib.Path("d"), line_no=0, timestamp=ts, cpu=cpu)

    def test_survivable_records_followed_by_a_fatal_one_form_a_chain(self):
        recs = [self._record(records.RecKind.SURVIVABLE, 179, 10.0),
                self._record(records.RecKind.SURVIVABLE, 179, 20.0),
                self._record(records.RecKind.OOPS, 179, 35.0),
                self._record(records.RecKind.OTHER_WARN, 5, 40.0)]
        out = pathlib.Path(tempfile.mkdtemp())
        report.write_analysis(out, recs, {}, [], [])
        text = (out / "census.md").read_text(encoding="utf-8")
        self.assertIn("升级链", text)
        self.assertIn("CPU 179", text)
        self.assertIn("第 1、2 条", text)
        self.assertIn("第 3 条", text)
        self.assertIn("25.0 秒", text)                         # 第一次可幸存记录到致命记录的时间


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
