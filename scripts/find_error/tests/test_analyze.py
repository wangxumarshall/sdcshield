import pathlib
import unittest

from scripts.find_error import analyze, kernel, records

FX = pathlib.Path(__file__).parent / "fixtures"
BASE = 0xFFFF80008013AD08


def fake_run(argv, timeout=120):
    if argv[0] == "nm":
        return (FX / "nm_sample.txt").read_text()
    return (FX / "find_busiest_group.asm").read_text()


def oops_record():
    return records.parse((FX / "oops_block.txt").read_text(), pathlib.Path("d"))[0]


def instr(addr, mnemonic, operands):
    return kernel.Instr(addr=addr, mnemonic=mnemonic, operands=operands, raw="")


class AnalyzeOopsTest(unittest.TestCase):
    def setUp(self):
        self.k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)

    def test_victim_and_far_form(self):
        a = analyze.analyze_record(oops_record(), self.k)
        self.assertEqual(a.victim.how, "pc")
        self.assertEqual(a.victim.addr, BASE + 0x140)
        self.assertEqual(a.victim.symbol, "find_busiest_group")
        self.assertEqual(a.far_form, "垃圾偏移")
        self.assertIs(a.wnr, False)
        self.assertEqual(a.address_reg, "x27")

    def test_suspects_ranked(self):
        a = analyze.analyze_record(oops_record(), self.k)
        regs = [(s.rank, s.bad_reg, s.addr - BASE, s.writer_kind) for s in a.suspects]
        self.assertEqual(regs[0], (1, "x20", 0x134, "load"))
        self.assertEqual(regs[1][1], "x1")
        self.assertEqual(a.source_type, "装载返回通路")
        self.assertEqual(a.family, "地址运算后接索引装载")

    def test_without_vmlinux(self):
        a = analyze.analyze_record(oops_record(), None)
        self.assertIsNone(a.victim)
        self.assertEqual(a.suspects, [])
        self.assertTrue(any("vmlinux" in n for n in a.notes))

    def test_unknown_symbol(self):
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=lambda argv, timeout=120: "")
        a = analyze.analyze_record(oops_record(), k)
        self.assertIsNone(a.victim)
        self.assertTrue(any("无法定位" in n for n in a.notes))


class AnalyzeSurvivableTest(unittest.TestCase):
    def setUp(self):
        self.rec = records.parse((FX / "spurious_block.txt").read_text(), pathlib.Path("d"))[0]

    def test_derive_esr_far_three_way_check(self):
        esr, far = analyze.derive_esr_far(self.rec)
        self.assertEqual((hex(esr), hex(far)), ("0x96000044", "0xffff6040060997d6"))
        # 异常类别由高 6 位决定：0x86000004 的类别是 0x21，与 x22 = 0x25 矛盾，必须判为不可信
        bad = records.Record(**{**self.rec.__dict__, "regs": {"x19": 0x86000004, "x21": 1, "x22": 0x25}})
        self.assertEqual(analyze.derive_esr_far(bad), (None, None))

    def test_survivable_path(self):
        a = analyze.analyze_record(self.rec, None)
        self.assertEqual(a.far_form, "无坏值（翻译侧故障）")
        self.assertIs(a.wnr, True)
        self.assertEqual(a.source_type, "翻译侧")
        self.assertEqual(a.family, "内核拷贝函数里的访存")
        self.assertEqual(a.syscall, "read")
        self.assertEqual(a.trigger, ("procfs_read", "/proc/interrupts"))

    def test_entry_trigger_futex_and_none(self):
        r = self.rec
        r2 = records.Record(**{**r.__dict__, "trace": [
            "el1h_64_sync+0x78/0x80", "_find_next_and_bit+0x18/0x80",
            "do_futex+0xec/0x1a0", "__arm64_sys_futex+0x80/0x198"]})
        self.assertEqual(analyze.entry_trigger(r2), ("futex_pingpong", ""))
        r3 = records.Record(**{**r.__dict__, "trace": ["el1h_64_sync+0x78/0x80", "foo+0x10/0x40"]})
        self.assertIsNone(analyze.entry_trigger(r3))


class TraceSiteTest(unittest.TestCase):
    def test_handler_frame_is_not_mistaken_for_the_sync_frame(self):
        # 真实调用栈里异常入口前面还有一帧 el1h_64_sync_handler，它的名字同样以 el1h_64_sync 开头
        rec = records.parse((FX / "spurious_block.txt").read_text(), pathlib.Path("d"))[0]
        rec.trace.insert(6, "el1h_64_sync_handler+0xd8/0xe8")
        self.assertEqual(analyze.trace_site(rec), "__memcpy+0x80/0x240")
        rec.trace = ["do_mem_abort+0x4c/0xa8", "el1h_64_sync+0x78/0x80", "el0_da+0x400/0x800", "foo+0x10/0x40"]
        self.assertIsNone(analyze.trace_site(rec))              # 用户态异常不是内核出错


class FarFormTest(unittest.TestCase):
    def test_forms(self):
        self.assertEqual(analyze.far_form(0x20, 0x96000004), "空指针加小偏移")
        self.assertEqual(analyze.far_form(0xA24000FFFF5CD22B, 0x96000007), "高位非零的非规范地址")
        self.assertEqual(analyze.far_form(None, None), "未知")


if __name__ == "__main__":
    unittest.main()
