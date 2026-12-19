import re
import unittest

from scripts.sdc_fuzzing import pressure


class PressureTest(unittest.TestCase):
    def test_p1_counts(self):
        cfg = pressure.PressureConfig(stores=4)
        self.assertEqual(pressure.p1_code(cfg, True).count('asm volatile("str %0, [%1]"'), 8)
        self.assertEqual(pressure.p1_code(pressure.PressureConfig(stores=2), False)
                         .count('asm volatile("str %0, [%1]"'), 4)

    def test_p2_counts(self):
        code = pressure.p2_code(pressure.PressureConfig(addr_checks=4))
        self.assertEqual(code.count("report_fail_msg"), 4)

    def test_p3_interval_and_final(self):
        cfg = pressure.PressureConfig(compare_interval_s=20.0)
        tick = pressure.p3_tick(cfg, "fe_check(test)")
        self.assertIn("20.0", tick)
        self.assertIn("fe_check(test)", tick)
        self.assertIn("fe_check(test)", pressure.p3_final("fe_check(test)"))
        self.assertIn("steady_clock", pressure.p3_decl() + tick)

    def test_no_literal_register_numbers(self):
        cfg = pressure.PressureConfig()
        blob = pressure.p1_code(cfg, True) + pressure.p2_code(cfg) + pressure.p3_decl()
        self.assertIsNone(re.search(r"asm volatile\(\"[^\"]*\b[xwqzd][0-9]{1,2}\b", blob))

    def test_values_come_from_random64(self):
        cfg = pressure.PressureConfig()
        self.assertIn("random64()", pressure.p1_code(cfg, True))
        self.assertNotRegex(pressure.p1_code(cfg, True), r"0x[0-9a-fA-F]{4,}")


if __name__ == "__main__":
    unittest.main()
