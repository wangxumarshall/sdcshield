import pathlib
import unittest

from scripts.sdc_fuzzing import census, records


def rec(kind, cpu, ts):
    return records.Record(kind=kind, source=pathlib.Path("d"), line_no=0, timestamp=ts, cpu=cpu)


class CensusTest(unittest.TestCase):
    def test_concentrated_ignores_other_warn(self):
        rs = [records.Record(kind=records.RecKind.SURVIVABLE, source=pathlib.Path("d"), line_no=0,
                             timestamp=float(i), cpu=179) for i in range(9)]
        rs += [records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=0,
                              timestamp=100.0, cpu=179)]
        rs += [records.Record(kind=records.RecKind.OTHER_WARN, source=pathlib.Path("d"), line_no=0,
                              timestamp=200.0, cpu=168) for _ in range(50)]
        c = census.census(rs)
        self.assertEqual(c.total, 10)
        self.assertEqual(c.top_cpu, 179)
        self.assertEqual(c.top_ratio, 1.0)
        self.assertTrue(c.concentrated)
        self.assertEqual(census.census(rs, kinds=(records.RecKind.OTHER_WARN,)).top_cpu, 168)

    def test_scattered(self):
        rs = [records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=0,
                             timestamp=float(i), cpu=i) for i in range(4)]
        c = census.census(rs)
        self.assertFalse(c.concentrated)
        self.assertEqual(c.top_ratio, 0.25)

    def test_empty(self):
        c = census.census([])
        self.assertEqual((c.total, c.top_cpu, c.concentrated), (0, None, False))

    def test_by_boot_splits_on_time_reset(self):
        rs = [rec(records.RecKind.OOPS, 1, 5.0), rec(records.RecKind.OOPS, 1, 9.0),
              rec(records.RecKind.OOPS, 1, 2.0)]
        self.assertEqual([len(g) for g in census.by_boot(rs)], [2, 1])


if __name__ == "__main__":
    unittest.main()
