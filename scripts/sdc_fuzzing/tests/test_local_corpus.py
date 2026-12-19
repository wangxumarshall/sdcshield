import pathlib
import unittest

from scripts.sdc_fuzzing import census, records

CORPUS = pathlib.Path("/home/sdc/vmcore/new-vmcore-dmesg")


class LocalCorpusTest(unittest.TestCase):
    """用本机留存的内核日志检查收集与切块的结果；样本目录不在时跳过。"""

    def test_counts_and_cpus(self):
        files = sorted(CORPUS.glob("*")) if CORPUS.is_dir() else []
        if len(files) != 30:
            self.skipTest(f"本机样本目录不可用（{len(files)} 个文件）")
        rs = records.dedup([r for f in files
                            for r in records.parse(f.read_text(errors="replace"), f)])
        surv = census.census(rs, kinds=(records.RecKind.SURVIVABLE,))
        self.assertEqual((surv.total, surv.top_cpu, surv.top_ratio), (520, 179, 1.0))
        self.assertEqual(sum(r.kind is records.RecKind.OOPS for r in rs), 30)
        fatal = census.census(rs, kinds=(records.RecKind.OOPS,))
        self.assertEqual((fatal.total, fatal.top_cpu), (30, 179))      # 与另一核的打印交织的那条也能读出 CPU
        other = census.census(rs, kinds=(records.RecKind.OTHER_WARN,))
        self.assertEqual(other.total, 583)      # 原始行数 584 里有一条是交织碎片，与后面的完整告警是同一次
        self.assertEqual(set(other.by_cpu), {50, 55, 168, 169, 180})


if __name__ == "__main__":
    unittest.main()
