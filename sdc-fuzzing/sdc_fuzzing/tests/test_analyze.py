import pathlib
import unittest

from sdc_fuzzing import analyze, kernel, records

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
        self.assertEqual(analyze.entry_trigger(r3), ("trampoline_flood", ""))   # 没有系统调用帧时的兜底


class TraceSiteTest(unittest.TestCase):
    def test_handler_frame_is_not_mistaken_for_the_sync_frame(self):
        # 真实调用栈里异常入口前面还有一帧 el1h_64_sync_handler，它的名字同样以 el1h_64_sync 开头
        rec = records.parse((FX / "spurious_block.txt").read_text(), pathlib.Path("d"))[0]
        rec.trace.insert(6, "el1h_64_sync_handler+0xd8/0xe8")
        self.assertEqual(analyze.trace_site(rec), "__memcpy+0x80/0x240")
        rec.trace = ["do_mem_abort+0x4c/0xa8", "el1h_64_sync+0x78/0x80", "el0_da+0x400/0x800", "foo+0x10/0x40"]
        self.assertIsNone(analyze.trace_site(rec))              # 用户态异常不是内核出错


class RegisterMathTest(unittest.TestCase):
    """不依赖 vmlinux 的寄存器数学自洽核验：对保留下来的寄存器逐个做算术检查。"""

    def test_register_relations_are_reported_without_vmlinux(self):
        a = analyze.analyze_record(oops_record(), None)
        joined = "\n".join(a.register_math)
        self.assertIn("出错地址 = x27 + 0x120", joined)       # 出错地址等于基址寄存器加指令里的偏移
        self.assertIn("x24 = x21 + 0x5350", joined)          # 两个保留下来的指针寄存器之间的关系
        self.assertNotIn("x27 + x", joined)                   # “a = a + b”这类恒成立的关系不报告

    def test_no_relations(self):
        rec = oops_record()
        rec.regs = {"x19": 5}
        a = analyze.analyze_record(rec, None)
        self.assertEqual(a.register_math, [])


class SourceKindTest(unittest.TestCase):
    def test_address_register_written_by_alu_from_clean_inputs_is_alu_error(self):
        # 出错地址与基址寄存器吻合，两个来源装回来的值都不异常：地址加法的结果本身可疑
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        rec = oops_record()
        rec.regs["x20"] = 0x1000                        # 装回来的值不再异常
        a = analyze.analyze_record(rec, k)
        self.assertEqual(a.source_type, "运算出错")

    def test_fault_address_in_another_register(self):
        # 出错地址与出错指令的地址操作数不吻合，但等于另一个保留下来的寄存器
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        rec = oops_record()
        rec.regs["x24"] = 0xFFFF604014586900
        rec.far = 0xFFFF604014586900                # 不等于 x27 + 288
        a = analyze.analyze_record(rec, k)
        self.assertEqual(a.source_type, "地址寄存器自身就是坏值")
        self.assertTrue(any("x24" in note for note in a.notes), a.notes)

    def test_store_pollution_when_no_load_feeds_the_address(self):
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        rec = oops_record()
        for name in ("x20", "x1", "x27"):
            rec.regs[name] = 0x1000
        a = analyze.analyze_record(rec, k)
        self.assertEqual(a.source_type, "写入污染或更早的损坏（需要 vmcore 才能继续追查）")


class MissingFaultAddressTest(unittest.TestCase):
    def test_record_without_fault_address_does_not_crash(self):
        k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        rec = oops_record()
        rec.far = None
        a = analyze.analyze_record(rec, k)
        self.assertIsNotNone(a.victim)
        self.assertTrue(any("没有出错地址" in note for note in a.notes), a.notes)


class ScaledIndexTest(unittest.TestCase):
    """出错指令的地址操作数带有扩展方式和放大量时（例如 [x0, w2, sxtw #3]），要按指令的原意计算地址：
    先取宽度、做扩展，再左移放大的位数。原来只做了符号扩展、没有左移，算出的地址与出错地址对不上。"""

    def _notes(self, operands, index_value, far):
        window = [instr(0x104, "ldr", operands)]
        analysis = analyze.Analysis(
            record=records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=1,
                                  cpu=7, far=far, sp=0xFFFF0000,
                                  regs={"x0": 0x1000, "x2": index_value, "sp": 0xFFFF0000}),
            victim=analyze.Victim(addr=0x104, symbol="f", frame="f+0x4/0x10", how="pc"),
            window=window)
        analyze.trace_fault_address(analysis, analysis.record, len(window) - 1)
        return analysis.notes

    def test_sign_extended_index_is_shifted(self):
        notes = self._notes("x1, [x0, w2, sxtw #3]", 0x1, 0x1008)
        self.assertTrue(any("吻合" in note and "不吻合" not in note for note in notes), notes)

    def test_sign_extension_makes_the_index_negative(self):
        notes = self._notes("x1, [x0, w2, sxtw #3]", 0xFFFFFFFF, 0xFF8)
        self.assertTrue(any("吻合" in note and "不吻合" not in note for note in notes), notes)

    def test_zero_extended_index_uses_only_the_low_32_bits(self):
        # 现场里保存的是 64 位的 x2；uxtw 只取它的低 32 位，高位必须忽略
        notes = self._notes("x1, [x0, w2, uxtw #3]", 0x100000001, 0x1008)
        self.assertTrue(any("吻合" in note and "不吻合" not in note for note in notes), notes)

    def test_64_bit_sign_extended_index(self):
        notes = self._notes("x1, [x0, x2, sxtx #3]", 0xFFFFFFFFFFFFFFFF, 0xFF8)
        self.assertTrue(any("吻合" in note and "不吻合" not in note for note in notes), notes)


class IndexedOperandTest(unittest.TestCase):
    def test_index_register_counts_towards_the_fault_address(self):
        # 0104 的真实记录：ldr x2, [x20, x0]，x20 由一条 ldp 装回来，出错地址 = x20 + x0
        window = [instr(0x100, "ldp", "x19, x20, [sp, #16]"), instr(0x104, "ldr", "x2, [x20, x0]")]
        analysis = analyze.Analysis(
            record=records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=1,
                                cpu=122, far=0x1800, sp=0xFFFF0000,
                                regs={"x20": 0x1000, "x0": 0x800, "sp": 0xFFFF0000}),
            victim=analyze.Victim(addr=0x104, symbol="alloc", frame="alloc+0x20c/0x3c0", how="pc"),
            window=window)
        analyze.trace_fault_address(analysis, analysis.record, len(window) - 1)
        analyze._classify_family(analysis)
        self.assertTrue(any("出错地址与 x20+x0 吻合" in note for note in analysis.notes), analysis.notes)
        self.assertEqual(analysis.source_type, "装载返回通路")
        self.assertEqual(analysis.suspects[0].bad_reg, "x20")
        self.assertEqual(analysis.suspects[0].instr.mnemonic, "ldp")

    def test_index_with_shift_and_immediate(self):
        window = [instr(0x100, "ldr", "x20, [x1, x2, lsl #3]"), instr(0x104, "ldr", "x3, [x20, x4, sxtw #2]"),
                  instr(0x108, "ldr", "x5, [x3, #16]")]
        analysis = analyze.Analysis(
            record=records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=1,
                                cpu=1, far=0x102C,
                                regs={"x1": 0x1000, "x2": 2, "x20": 0x1010, "x4": 3, "x3": 0x101C}),
            victim=analyze.Victim(addr=0x108, symbol="f", frame="f+0x8/0x10", how="pc"), window=window)
        analyze.trace_fault_address(analysis, analysis.record, len(window) - 1)
        analyze._classify_family(analysis)
        self.assertTrue(any("出错地址与 x3+16 吻合" in note for note in analysis.notes), analysis.notes)


class ControlFlowBarrierTest(unittest.TestCase):
    """回溯“谁写入了这个寄存器”只能顺着顺序执行的路径找。
    0104 的两条真实记录里，按地址顺序找到的写入指令其实隔着一条 ret，不在出错指令的执行路径上。"""

    def analyze_window(self, window, regs, far=0x1800):
        regs = dict(regs, sp=0xFFFF0000)
        analysis = analyze.Analysis(
            record=records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=1,
                                  cpu=122, far=far, sp=0xFFFF0000, regs=regs),
            victim=analyze.Victim(addr=window[-1].addr, symbol="f", frame="f+0x8/0x10", how="pc"),
            window=window)
        analyze.trace_fault_address(analysis, analysis.record, len(window) - 1)
        analyze._classify_family(analysis)
        return analysis

    def test_adjacent_load_is_the_suspect(self):
        a = self.analyze_window([instr(0x100, "ldp", "x19, x20, [sp, #16]"), instr(0x104, "ldr", "x2, [x20, x0]")],
                                {"x20": 0x1000, "x0": 0x800})
        self.assertEqual([(s.bad_reg, s.instr.mnemonic) for s in a.suspects], [("x20", "ldp")])

    def test_return_ends_the_path(self):
        # 0104 记录 4：ldp x19, x20, [sp, #16] 之后是 ret。ret 后面的代码是从别处跳过来的，x20 不是这条 ldp 装回来的
        a = self.analyze_window([instr(0x100, "ldp", "x19, x20, [sp, #16]"), instr(0x104, "ret", ""),
                                 instr(0x108, "ldr", "x2, [x20, x0]")],
                                {"x20": 0x1000, "x0": 0x800})
        self.assertEqual(a.suspects, [])
        self.assertTrue(any("ret" in note and "执行路径" in note for note in a.notes), a.notes)
        self.assertEqual(a.source_type, "未知")

    def test_unconditional_branch_ends_the_path(self):
        a = self.analyze_window([instr(0x100, "ldr", "x20, [x4]"), instr(0x104, "b", "ffff800080175be0 <f>"),
                                 instr(0x108, "ldr", "x2, [x20, x0]")],
                                {"x20": 0x1000, "x0": 0x800})
        self.assertEqual(a.suspects, [])

    def test_conditional_branch_keeps_the_fallthrough_path(self):
        a = self.analyze_window([instr(0x100, "ldr", "x20, [x4]"), instr(0x104, "cbz", "x5, ffff800080175be0 <f>"),
                                 instr(0x108, "ldr", "x2, [x20, x0]")],
                                {"x20": 0x1000, "x0": 0x800})
        self.assertEqual([(s.bad_reg, s.instr.mnemonic) for s in a.suspects], [("x20", "ldr")])

    def test_call_clobbers_caller_saved_registers_only(self):
        # 0104 记录 11 的形状：x1 是调用者保存的寄存器，调用之后它的值由被调用的函数决定
        a = self.analyze_window([instr(0x100, "ldp", "x1, x19, [x4, #-48]"), instr(0x104, "bl", "ffff800080ea0c00 <__memcpy>"),
                                 instr(0x108, "ldp", "x12, x13, [x1]")],
                                {"x1": 0xFFFF0820}, far=0xFFFF0820)
        self.assertTrue(any("出错地址与 x1 吻合" in note for note in a.notes), a.notes)
        self.assertEqual(a.suspects, [])
        self.assertTrue(any("调用" in note and "x1" in note for note in a.notes), a.notes)

    def test_call_preserves_callee_saved_registers(self):
        a = self.analyze_window([instr(0x100, "ldp", "x1, x20, [x4, #-48]"), instr(0x104, "bl", "ffff800080ea0c00 <f>"),
                                 instr(0x108, "ldr", "x2, [x20, x0]")],
                                {"x20": 0x1000, "x0": 0x800})
        self.assertEqual([(s.bad_reg, s.instr.mnemonic) for s in a.suspects], [("x20", "ldp")])


class SurvivableNotesTest(unittest.TestCase):
    def test_notes_when_no_vmlinux_and_when_function_is_unknown(self):
        a = analyze.analyze_record(survivable_record(), None)
        self.assertTrue(any("没有 vmlinux" in note for note in a.notes), a.notes)
        empty = kernel.KernelImage(pathlib.Path("vmlinux"), run=lambda argv, timeout=120: "")
        a = analyze.analyze_record(survivable_record(), empty)
        self.assertTrue(any("无法定位" in note for note in a.notes), a.notes)


class TrampolineFallbackTest(unittest.TestCase):
    def test_trace_without_syscall_frame_falls_back_to_trampoline(self):
        rec = survivable_record()
        rec.trace = ["__do_kernel_fault+0x130/0x1b8", "el1h_64_sync+0x78/0x80",
                     "__memcpy+0x80/0x240", "seq_printf+0xc4/0xe8"]
        self.assertEqual(analyze.entry_trigger(rec), ("trampoline_flood", ""))


def survivable_record():
    return records.parse((FX / "spurious_block.txt").read_text(), pathlib.Path("d"))[0]


class FarFormTest(unittest.TestCase):
    def test_forms(self):
        self.assertEqual(analyze.far_form(0x20, 0x96000004), "空指针加小偏移")
        self.assertEqual(analyze.far_form(0xA24000FFFF5CD22B, 0x96000007), "高位非零的非规范地址")
        self.assertEqual(analyze.far_form(None, None), "未知")


if __name__ == "__main__":
    unittest.main()
