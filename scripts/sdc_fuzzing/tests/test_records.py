import pathlib
import unittest

from scripts.sdc_fuzzing import records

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
        # 两片致命碎片合成一条（没有寄存器现场，所以仍不完整）；中间那条只有标题的告警碎片随之并入
        self.assertEqual([r.kind for r in recs], [records.RecKind.OOPS])
        fatal = recs[0]
        self.assertIsNone(fatal.cpu)
        self.assertIn("Unable to handle kernel paging request", fatal.text)
        self.assertIn("Internal error: Oops", fatal.text)

    def test_dedup(self):
        text = (FX / "oops_block.txt").read_text()
        recs = records.parse(text + text, self.src)
        self.assertEqual(len(records.dedup(recs)), 1)

    def test_dedup_keeps_different_timestamps(self):
        # 同一个文件里，内核时间戳不同的记录是不同的事故，哪怕进程号、CPU、寄存器现场都一样
        # （同一个进程会周期性地在同一个地址出错）
        text = (FX / "oops_block.txt").read_text()
        other = text.replace("[ 1456.", "[ 9966.")
        recs = records.parse(text, self.src) + records.parse(other, self.src)
        self.assertEqual(len(records.dedup(recs)), 2)


class StripPrefixTest(unittest.TestCase):
    def test_kernel_and_syslog_and_bare(self):
        self.assertEqual(records.strip_prefix("[  12.5] a"), (12.5, "a"))
        self.assertEqual(records.strip_prefix("Sep  4 12:33:31 host kernel: b"), (None, "b"))
        self.assertEqual(records.strip_prefix("c"), (None, "c"))


if __name__ == "__main__":
    unittest.main()


class NestedPrefixTest(unittest.TestCase):
    """日志行前面可能叠着多层前缀（syslog 前缀 + 内核时间戳，或 journalctl 导出的时间）。"""

    def _check_fatal(self, line_prefix):
        text = line_prefix + "Unable to handle kernel paging request at virtual address ffffd77069c697e0\n"
        text += line_prefix + "Internal error: Oops: 0000000096000006 [#1] SMP\n"
        text += line_prefix + "CPU: 179 PID: 56263 Comm: sftp-server Kdump: loaded Not tainted 6.6.0-145.3.23.154.oe2403sp3.aarch64 #1\n"
        text += line_prefix + "pc : find_busiest_group+0x140/0xb60\n"
        text += line_prefix + "sp : ffff8000e6f6b740\n"
        text += line_prefix + "x29: ffff8000e6f6b8c0 x28: ffff8000e6f6b770 x27: ffffd77069c696c0\n"
        text += line_prefix + "x20: 0000000000000000 x19: ffff8000e6f6b950 x18: 0000000000000000\n"
        text += line_prefix + "Call trace:\n"
        text += line_prefix + " find_busiest_group+0x140/0xb60\n"
        text += line_prefix + "---[ end trace 0000000000000000 ]---\n"
        (rec,) = records.parse(text, pathlib.Path("d"))
        self.assertIs(rec.kind, records.RecKind.OOPS)
        self.assertEqual(rec.pc_sym, "find_busiest_group+0x140/0xb60")
        self.assertEqual(len(rec.trace), 1)
        self.assertEqual(rec.regs["x27"], 0xFFFFD77069C696C0)
        self.assertTrue(rec.complete, "叠了多层前缀的记录应当完整")

    def test_syslog_plus_kernel_timestamp(self):
        self._check_fatal("Sep  4 12:33:31 host kernel: [ 397.285155] ")

    def test_journalctl_short_iso(self):
        self._check_fatal("2026-09-04T12:33:31+08:00 host kernel: ")


class DedupAcrossSourcesTest(unittest.TestCase):
    def test_same_event_in_dump_and_messages_counts_once(self):
        dump = (FX / "oops_block.txt").read_text()
        messages = "\n".join("Sep  4 12:33:31 host kernel: " + line for line in dump.splitlines()) + "\n"
        recs = records.parse(dump, pathlib.Path("vmcore-dmesg.txt"))
        recs += records.parse(messages, pathlib.Path("messages"))
        self.assertEqual(len(records.dedup(recs)), 1)


class BadModeTest(unittest.TestCase):
    def test_bad_mode_is_fatal(self):
        text = ("[   1.0] Bad mode in SError handler detected on CPU5, code 0xbf000000 -- SError\n"
                "[   1.1] CPU: 5 PID: 10 Comm: bash Kdump: loaded Not tainted 6.6.0-1.aarch64 #1\n"
                "[   1.2] pstate: 60400009 (nZCv daif +PAN -UAO -TCO -DIT -SSBS BTYPE=--)\n"
                "[   1.3] pc : foo+0x10/0x40\n"
                "[   1.4] sp : ffff800000000000\n"
                "[   1.5] x29: ffff800000000010 x28: 0000000000000001 x27: 0000000000000002\n"
                "[   1.6] Call trace:\n"
                "[   1.7]  foo+0x10/0x40\n"
                "[   1.8] ---[ end trace 0000000000000000 ]---\n")
        (rec,) = records.parse(text, pathlib.Path("d"))
        self.assertIs(rec.kind, records.RecKind.OOPS)
        self.assertEqual(rec.cpu, 5)


class InterleavedDumpsTest(unittest.TestCase):
    def _block(self):
        return ("[ 397.268529] Unable to handle kernel paging request at virtual address ffffb75e3dfa97e0\n"
                "[ 397.338855] Internal error: Oops: 0000000096000007 [#1] SMP\n"
                "[ 397.375316] CPU: 180 PID: 73728 Comm: in:imjournal Kdump: loaded Tainted: G        W 6.6.0-1.aarch64 #1\n"
                "[ 397.376663] pc : __list_add_valid_or_report+0x8c/0xe0\n"
                "[ 397.377602] sp : ffff8001dfc5b650\n"
                "[ 397.380000] x29: ffff8001dfc5b650 x28: ffff6057fffbe990 x27: 0000000000000001\n"
                "[ 397.381000] x22: 0000000000000025 x21: ffff6057fffbe990 x19: 0000000096000007\n"
                "\n"
                "[ 397.384566] CPU: 179 PID: 73729 Comm: rs:main Q:Reg Kdump: loaded Tainted: G        W 6.6.0-1.aarch64 #1\n"
                "[ 397.386585] pc : find_busiest_group+0x140/0xb60\n"
                "[ 397.387900] sp : ffff8001dfc63740\n"
                "[ 397.388000] x29: ffff8001dfc63740 x28: ffff6057fffbe991 x27: ffffb75e3dfa96c0\n"
                "[ 397.389000] x22: 0000000000000025 x21: ffffb75e3dfa97e0 x19: 0000000096000007\n"
                "[ 397.400604] Call trace:\n"
                "[ 397.400610]  find_busiest_group+0x140/0xb60\n"
                "[ 397.410503] ---[ end trace 0000000000000000 ]---\n")

    def test_fatal_takes_the_dump_whose_far_matches(self):
        # 两个核同时打印：致命运氧记录的现场是 x21 等于出错地址的那一份
        (rec,) = records.parse(self._block(), pathlib.Path("d"))
        self.assertIs(rec.kind, records.RecKind.OOPS)
        self.assertEqual(rec.cpu, 179)
        self.assertEqual(rec.comm, "rs:main Q:Reg")
        self.assertEqual(rec.pc_sym, "find_busiest_group+0x140/0xb60")
        self.assertEqual(rec.regs["x27"], 0xFFFFB75E3DFA96C0)
        self.assertTrue(rec.complete)

    def test_leading_fragment_merges_into_the_complete_record(self):
        # 出错地址行单独成了一片，后面才是带寄存器现场的完整记录：两片应合成一条完整的致命记录
        fragment = "[ 397.268529] Unable to handle kernel paging request at virtual address ffffb75e3dfa97e0\n"
        recs = records.parse(fragment + self._block().replace("[ 397.268529] Unable to handle kernel paging request at virtual address ffffb75e3dfa97e0\n", ""), pathlib.Path("d"))
        fatals = [r for r in recs if r.kind is records.RecKind.OOPS]
        self.assertEqual(len(fatals), 1)
        self.assertTrue(fatals[0].complete)
        self.assertEqual(fatals[0].cpu, 179)
        self.assertEqual(fatals[0].far, 0xFFFFB75E3DFA97E0)

    def test_blank_line_does_not_end_a_record(self):
        text = (FX / "oops_block.txt").read_text().replace(
            "[ 1456.454163] x29:", "\n[ 1456.454163] x29:")
        (rec,) = records.parse(text, pathlib.Path("d"))
        self.assertTrue(rec.complete)
        self.assertIn("x29", rec.regs)
