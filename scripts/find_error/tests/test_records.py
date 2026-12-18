import pathlib
import unittest

from scripts.find_error import records

FX = pathlib.Path(__file__).parent / "fixtures"


class ParseTest(unittest.TestCase):
    def setUp(self):
        self.src = pathlib.Path("dmesg.txt")

    def test_oops(self):
        (rec,) = records.parse((FX / "oops_block.txt").read_text(), self.src)
        self.assertIs(rec.kind, records.RecKind.OOPS)
        self.assertEqual((rec.cpu, rec.pid, rec.comm), (179, 56263, "sftp-server"))
        self.assertEqual(rec.kernel_release, "6.6.0-145.3.23.154.oe2403sp3.aarch64")
        self.assertEqual(rec.pc_sym, "find_busiest_group+0x140/0xb60")
        self.assertEqual(rec.esr, 0x96000006)
        self.assertEqual(rec.far, 0xFFFFD77069C697E0)
        self.assertIs(rec.wnr, False)
        self.assertEqual(rec.regs["x27"], 0xFFFFD77069C696C0)
        self.assertEqual(rec.regs["x20"], 0)
        self.assertEqual(rec.trace[0], "find_busiest_group+0x140/0xb60")
        self.assertEqual(rec.code_words, ["f9400782", "f879d814", "2a1903e0", "8b14003b", "f9409377"])
        self.assertTrue(rec.complete)

    def test_spurious_pairs_with_warning(self):
        (rec,) = records.parse((FX / "spurious_block.txt").read_text(), self.src)
        self.assertIs(rec.kind, records.RecKind.SURVIVABLE)
        self.assertEqual(rec.cpu, 179)
        self.assertEqual(rec.spurious_addr, 0xFFFF6040060997D6)
        self.assertEqual(rec.regs["x21"], 0xFFFF6040060997D6)
        self.assertIn("__memcpy+0x80/0x240", rec.trace)

    def test_list_debug_is_other_warn(self):
        (rec,) = records.parse((FX / "list_debug_block.txt").read_text(), self.src)
        self.assertIs(rec.kind, records.RecKind.OTHER_WARN)
        self.assertEqual(rec.cpu, 168)

    def test_three_blocks_in_one_file(self):
        text = "\n".join((FX / f).read_text() for f in
                         ("oops_block.txt", "spurious_block.txt", "list_debug_block.txt"))
        kinds = [r.kind for r in records.parse(text, self.src)]
        self.assertEqual(kinds, [records.RecKind.OOPS, records.RecKind.SURVIVABLE, records.RecKind.OTHER_WARN])

    def test_no_timestamp_prefix_and_truncated_block(self):
        text = "WARNING: CPU: 50 PID: 7 at lib/list_debug.c:52 __list_add_valid+0x10/0x40\n"
        (rec,) = records.parse(text, self.src)
        self.assertIsNone(rec.timestamp)
        self.assertIs(rec.kind, records.RecKind.UNKNOWN)
        self.assertFalse(rec.complete)

    def test_fatal_header_without_registers_stays_fatal(self):
        # 与其他内核打印交织的致命记录：标题行在，但寄存器行没有落进这条记录
        text = ("[   1.0] Unable to handle kernel paging request at virtual address ffffb75e3dfa97e0\n"
                "[   1.1] Mem abort info:\n"
                "[   1.2]   ESR = 0x0000000096000007\n"
                "[   1.3] Modules linked in: nft_fib\n"
                "[   1.4] Internal error: Oops: 0000000096000007 [#1] SMP\n"
                "[   1.5] Modules linked in:\n")
        (rec,) = records.parse(text, self.src)
        self.assertIs(rec.kind, records.RecKind.OOPS)
        self.assertEqual(rec.far, 0xFFFFB75E3DFA97E0)
        self.assertIsNone(rec.cpu)
        self.assertFalse(rec.complete)

    def test_split_pieces_of_one_fatal_incident_merge(self):
        # 出错地址行与 Oops 标题行之间插进了别的告警的标题行：两片应合并为一条致命记录
        text = ("[   1.0] Unable to handle kernel paging request at virtual address ffffb75e3dfa97e0\n"
                "[   1.1] WARNING: CPU: 180 PID: 7 at lib/list_debug.c:29 __list_add_valid_or_report+0x8c/0xe0\n"
                "[   1.2] Internal error: Oops: 0000000096000007 [#1] SMP\n"
                "[   1.3] Modules linked in:\n")
        recs = records.parse(text, self.src)
        self.assertEqual([r.kind for r in recs], [records.RecKind.OOPS, records.RecKind.UNKNOWN])
        self.assertIsNone(recs[0].cpu)

    def test_dedup(self):
        text = (FX / "oops_block.txt").read_text()
        recs = records.parse(text + text, self.src)
        self.assertEqual(len(records.dedup(recs)), 1)

    def test_dedup_keeps_different_timestamps(self):
        # 不同次开机里进程号、CPU 相同是常事：时间戳不同的记录是不同的事故，不能合并
        text = (FX / "oops_block.txt").read_text()
        other = text.replace("[ 1456.", "[ 9966.")
        recs = records.parse(text, pathlib.Path("a")) + records.parse(other, pathlib.Path("b"))
        self.assertEqual(len(records.dedup(recs)), 2)


class StripPrefixTest(unittest.TestCase):
    def test_kernel_and_syslog_and_bare(self):
        self.assertEqual(records.strip_prefix("[  12.5] a"), (12.5, "a"))
        self.assertEqual(records.strip_prefix("Sep  4 12:33:31 host kernel: b"), (None, "b"))
        self.assertEqual(records.strip_prefix("c"), (None, "c"))


if __name__ == "__main__":
    unittest.main()
