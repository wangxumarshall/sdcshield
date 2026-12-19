import pathlib
import unittest

from sdc_fuzzing import analyze, kernel, lift, records

FX = pathlib.Path(__file__).parent / "fixtures"
BASE = 0xFFFF80008013AD08


def fake_run(argv, timeout=120):
    if argv[0] == "nm":
        return (FX / "nm_sample.txt").read_text()
    return (FX / "find_busiest_group.asm").read_text()


def instr(addr, mnemonic, operands):
    return kernel.Instr(addr=addr, mnemonic=mnemonic, operands=operands, raw="")


class ClassifyTest(unittest.TestCase):
    def test_classes(self):
        c = lift.classify
        self.assertEqual(c(instr(0, "ldr", "x20, [x0, w25, sxtw #3]")), "load")
        self.assertEqual(c(instr(0, "ldp", "x0, x1, [sp, #8]")), "load")
        self.assertEqual(c(instr(0, "ldr", "q0, [x1]")), "load")
        self.assertEqual(c(instr(0, "strb", "w6, [x0]")), "store")
        self.assertEqual(c(instr(0, "stp", "x29, x30, [sp, #-16]!")), "store")
        self.assertEqual(c(instr(0, "add", "x27, x1, x20")), "alu")
        self.assertEqual(c(instr(0, "mrs", "x0, tpidr_el0")), "mrs_tpidr")
        self.assertEqual(c(instr(0, "mrs", "x0, tpidr_el1")), "kernel_only")
        self.assertEqual(c(instr(0, "dc", "civac, x0")), "kernel_only")
        self.assertEqual(c(instr(0, "bl", "ffff8000 <f>")), "branch")
        self.assertEqual(c(instr(0, "ret", "")), "branch")


class LiftWindowTest(unittest.TestCase):
    def setUp(self):
        self.k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
        self.a = analyze.analyze_record(
            records.parse((FX / "oops_block.txt").read_text(), pathlib.Path("d"))[0], self.k)

    def test_keeps_suspect_to_victim(self):
        r = lift.lift_window(self.a)
        self.assertEqual(r.status, "ok")
        addrs = [it.instr.addr - BASE for it in r.items]
        self.assertEqual(addrs, [0x134, 0x13C, 0x140])
        self.assertEqual([it.role for it in r.items], ["pinned", "pinned", "pinned"])
        self.assertIn('asm volatile("ldr %0, [%1, %w2, sxtw #3]"', r.items[0].code)
        self.assertIn('asm volatile("add %0, %1, %2"', r.items[1].code)
        self.assertEqual(r.expect_instr, "ldr")
        self.assertGreater(r.compare_bytes, 0)

    def test_truncation_drops_instructions_before_a_call(self):
        self.a.window = [instr(BASE + 0x134, "ldr", "x20, [x0, w25, sxtw #3]"),
                         instr(BASE + 0x138, "bl", "ffff8000 <f>"),
                         instr(BASE + 0x13C, "add", "x27, x1, x20"),
                         instr(BASE + 0x140, "ldr", "x23, [x27, #288]")]
        r = lift.lift_window(self.a)
        self.assertEqual(r.status, "truncated")
        self.assertEqual([it.instr.addr - BASE for it in r.items], [0x13C, 0x140])

    def test_unsupported_instruction_truncates_instead_of_skipping(self):
        # 序列里有一条现在还不会转写的指令：丢掉它和它之前的指令，从它之后重新开始
        csel = instr(BASE + 0x134, "csel", "x3, x4, x3, ne")
        self.a.suspects = [analyze.Suspect(addr=csel.addr, instr=csel, bad_reg="x3", bad_value=0,
                                           writer_kind="alu", reason="", rank=1)]
        self.a.window = [instr(BASE + 0x130, "ldr", "x20, [x0]"), csel,
                         instr(BASE + 0x138, "ldr", "x1, [x3]"),
                         instr(BASE + 0x13c, "add", "x2, x1, x20"),
                         instr(BASE + 0x140, "str", "x2, [x28, #8]")]
        r = lift.lift_window(self.a)
        self.assertEqual(r.status, "truncated")
        self.assertEqual([(it.instr.addr - BASE) for it in r.items], [0x138, 0x13C, 0x140])

    def test_skip_when_victim_is_kernel_only(self):
        self.a.suspects = []
        self.a.window = [instr(BASE + 0x138, "ldr", "x20, [x0]"),
                         instr(BASE + 0x140, "mrs", "x0, tpidr_el1")]
        r = lift.lift_window(self.a)
        self.assertEqual(r.status, "skip")
        self.assertIn("无法转写", r.reason)

    def test_register_offset_without_extension(self):
        # 不带扩展方式和移位的寄存器偏移；目的寄存器同时是基址寄存器
        code = lift._template(instr(0, "ldr", "x3, [x3, x2]"))[1]
        self.assertEqual(code, 'uint64_t v_in_x3 = v_x3; asm volatile("ldr %0, [%1, %2]" : "=r"(v_x3) : '
                              '"r"(v_in_x3), "r"(v_x2) : "memory");')

    def test_item_inputs_name_the_registers_read(self):
        r = lift.lift_window(self.a)
        self.assertEqual(r.items[0].inputs, ["x0", "x25"])
        self.assertEqual(r.items[1].inputs, ["x1", "x20"])
        self.assertEqual(r.items[2].inputs, ["x27"])


class ModelCodeTest(unittest.TestCase):
    """每条钉住的指令都要有一句等价的纯 C++ 计算，用来从同样的输入算出黄金值。"""

    def test_model_lines(self):
        m = lift.model_code
        self.assertEqual(m(instr(0, "ldr", "x20, [x0, w25, sxtw #3]")),
                         "m_x20 = *(uint64_t *)(uintptr_t)(m_x0 + ((int64_t)(int32_t)m_x25 << 3));")
        self.assertEqual(m(instr(0, "ldr", "x23, [x27, #288]")),
                         "m_x23 = *(uint64_t *)(uintptr_t)(m_x27 + 288);")
        self.assertEqual(m(instr(0, "ldr", "w2, [x21]")),
                         "m_x2 = *(uint32_t *)(uintptr_t)(m_x21);")
        self.assertEqual(m(instr(0, "ldp", "x0, x1, [sp, #8]")),
                         "m_x0 = *(uint64_t *)(uintptr_t)(m_sp + 8); "
                         "m_x1 = *(uint64_t *)(uintptr_t)(m_sp + 16);")
        self.assertEqual(m(instr(0, "add", "x27, x1, x20")), "m_x27 = m_x1 + m_x20;")
        self.assertEqual(m(instr(0, "sub", "x5, x5, #16")), "m_x5 = m_x5 - 16;")
        self.assertEqual(m(instr(0, "str", "x2, [x28, #8]")),
                         "*(uint64_t *)(uintptr_t)(m_x28 + 8) = m_x2;")
        self.assertEqual(m(instr(0, "ldr", "x3, [x3, x2]")),
                         "m_x3 = *(uint64_t *)(uintptr_t)(m_x3 + m_x2);")
        self.assertEqual(m(instr(0, "strb", "w6, [x0]")),
                         "*(uint8_t *)(uintptr_t)(m_x0) = (uint8_t)m_x6;")

    def test_pair_store_writes_both_registers(self):
        # 0104 记录 1：钉住的 stp 往内存写两个寄存器，模型原来只写第一个——
        # 两条路径的缓冲区内容因此不同，用例在健康核上比较缓冲区也会失败
        m = lift.model_code
        self.assertEqual(m(instr(0, "stp", "x23, x24, [sp, #48]")),
                         "*(uint64_t *)(uintptr_t)(m_sp + 48) = m_x23; "
                         "*(uint64_t *)(uintptr_t)(m_sp + 56) = m_x24;")
        self.assertEqual(m(instr(0, "stp", "x29, x30, [sp]")),
                         "*(uint64_t *)(uintptr_t)(m_sp) = m_x29; "
                         "*(uint64_t *)(uintptr_t)(m_sp + 8) = m_x30;")

    def test_pair_access_is_spaced_by_the_access_width(self):
        # ldp/stp 的第二个寄存器紧挨着第一个：64 位访问间隔 8 字节，32 位访问间隔 4 字节。
        # 原来固定按 8 字节算，ldp w 的模型读错了位置，生成的用例在健康核上也与黄金值不同
        m = lift.model_code
        self.assertEqual(m(instr(0, "ldp", "w0, w1, [sp, #8]")),
                         "m_x0 = *(uint32_t *)(uintptr_t)(m_sp + 8); "
                         "m_x1 = *(uint32_t *)(uintptr_t)(m_sp + 12);")
        self.assertEqual(m(instr(0, "stp", "w23, w24, [sp, #48]")),
                         "*(uint32_t *)(uintptr_t)(m_sp + 48) = (uint32_t)m_x23; "
                         "*(uint32_t *)(uintptr_t)(m_sp + 52) = (uint32_t)m_x24;")

    def test_pair_load_whose_base_is_also_a_destination(self):
        # ldp w0, w1, [x0]：硬件用原来的 x0 计算两个数据的地址。模型如果先写入 m_x0、再算第二个地址，
        # 第二次装载就会从读到的数据值那里读（0104 实测：SIGSEGV，故障地址 0x2d24）——要先把地址都算出来
        m = lift.model_code
        self.assertEqual(m(instr(0, "ldp", "w0, w1, [x0]")),
                         "uint64_t fe_addr0 = (m_x0), fe_addr1 = (m_x0 + 4); "
                         "m_x0 = *(uint32_t *)(uintptr_t)(fe_addr0); m_x1 = *(uint32_t *)(uintptr_t)(fe_addr1);")
        # 索引寄存器是目的寄存器时同理
        text = m(instr(0, "ldp", "x1, x2, [x20, x1]"))
        self.assertIn("uint64_t fe_addr0 = (m_x20 + m_x1), fe_addr1 = (m_x20 + 8 + m_x1); ", text)
        # 基址和索引都不是目的寄存器时，写法不变
        self.assertEqual(m(instr(0, "ldp", "x0, x1, [sp, #8]")),
                         "m_x0 = *(uint64_t *)(uintptr_t)(m_sp + 8); "
                         "m_x1 = *(uint64_t *)(uintptr_t)(m_sp + 16);")

    def test_signed_loads_sign_extend_in_the_model(self):
        # ldrsb、ldrsh、ldrsw 读出的值带符号扩展。原来的模型按无符号类型读取，ldrsw 还按 64 位读 8 个字节，
        # 与钉住的指令结果不同，生成的用例在健康核上也与黄金值不一致
        m = lift.model_code
        self.assertEqual(m(instr(0, "ldrsw", "x0, [x1, #8]")),
                         "m_x0 = (uint64_t)(int64_t)*(int32_t *)(uintptr_t)(m_x1 + 8);")
        self.assertEqual(m(instr(0, "ldrsh", "x3, [x3, x2]")),
                         "m_x3 = (uint64_t)(int64_t)*(int16_t *)(uintptr_t)(m_x3 + m_x2);")
        # 目的是 32 位寄存器时，符号扩展只到 32 位，写入时高 32 位清零
        self.assertEqual(m(instr(0, "ldrsb", "w2, [x21]")),
                         "m_x2 = (uint64_t)(uint32_t)(int32_t)*(int8_t *)(uintptr_t)(m_x21);")
        # 无符号的装载不变
        self.assertEqual(m(instr(0, "ldr", "w2, [x21]")), "m_x2 = *(uint32_t *)(uintptr_t)(m_x21);")
        self.assertEqual(m(instr(0, "ldr", "x0, [x1, #8]")), "m_x0 = *(uint64_t *)(uintptr_t)(m_x1 + 8);")

    def test_shifted_register_operands_are_modelled_for_every_shift(self):
        # 内联汇编接受 lsl、lsr、asr、ror 四种移位形式，模型原来只算前两种：asr、ror 的指令被当作没有移位，
        # 结果与钉住的指令不同，这类用例在第三道验证被删除
        text = lift.model_code(instr(0, "add", "x0, x1, x2, asr #1"))
        self.assertIn("m_x1 + (uint64_t)((int64_t)(m_x2) >> 1)", text)          # 算术右移：补符号位
        text = lift.model_code(instr(0, "orr", "x3, x3, x4, ror #63"))
        self.assertIn("((m_x4 >> 63) | (m_x4 << 1))", text)                    # 循环右移 63 位 = 左移 1 位
        text = lift.model_code(instr(0, "add", "w0, w1, w2, asr #1"))
        self.assertIn("(int32_t)(uint32_t)(m_x2) >> 1", text)                   # 32 位形式只在低 32 位里移
        text = lift.model_code(instr(0, "orr", "w3, w3, w4, ror #31"))
        self.assertIn("((uint32_t)(m_x4) >> 31) | ((uint32_t)(m_x4) << 1)", text)

    def test_store_of_the_zero_register_stores_zero(self):
        # str xzr, [x0] 是内核里常见的“把内存清零”的写法。零寄存器没有对应的变量，
        # 原来会生成 v_None、m_None，编译失败，这类用例全部被删除
        self.assertEqual(lift._template(instr(0, "str", "xzr, [x0]")),
                         ("pinned", 'asm volatile("str %0, [%1]" : : "r"(0), "r"(v_x0) : "memory");'))
        self.assertEqual(lift._template(instr(0, "str", "wzr, [x20, #16]")),
                         ("pinned", 'asm volatile("str %w0, [%1, #16]" : : "r"(0), "r"(v_x20) : "memory");'))
        self.assertEqual(lift.model_code(instr(0, "str", "xzr, [x0]")),
                         "*(uint64_t *)(uintptr_t)(m_x0) = 0;")
        self.assertEqual(lift.model_code(instr(0, "str", "wzr, [x20, #16]")),
                         "*(uint32_t *)(uintptr_t)(m_x20 + 16) = (uint32_t)0;")
        self.assertEqual(lift.reads(instr(0, "str", "xzr, [x0]")), ["x0"])      # 零寄存器不是读到的寄存器
        with self.assertRaises(ValueError):
            lift._template(instr(0, "ldr", "xzr, [x0]"))                       # 装载到零寄存器没有意义，不支持

class NarrowRegisterTest(unittest.TestCase):
    """32 位寄存器（w）的运算指令要按 32 位形式钉住：只看低 32 位，结果的高 32 位清零。
    原来把它映射成 64 位寄存器，钉住的是 64 位形式的指令，与内核里出错的那条不是同一条指令。"""

    def test_alu_with_32_bit_registers_is_pinned_in_32_bit_form(self):
        self.assertEqual(lift._template(instr(0, "add", "w0, w1, w2")),
                         ("pinned", 'asm volatile("add %w0, %w1, %w2" : "=r"(v_x0) : "r"(v_x1), "r"(v_x2));'))
        self.assertIn('"sub %w0, %w1, #16"', lift._template(instr(0, "sub", "w5, w5, #16"))[1])
        self.assertIn('"add %w0, %w1, %w2, lsl #3"', lift._template(instr(0, "add", "w5, w5, w2, lsl #3"))[1])
        # 64 位寄存器的指令不变
        self.assertEqual(lift._template(instr(0, "add", "x0, x1, x2")),
                         ("pinned", 'asm volatile("add %0, %1, %2" : "=r"(v_x0) : "r"(v_x1), "r"(v_x2));'))

    def test_model_computes_32_bit_results_and_clears_the_upper_half(self):
        m = lift.model_code
        self.assertEqual(m(instr(0, "add", "w27, w1, w20")),
                         "m_x27 = (uint64_t)(uint32_t)((uint32_t)(m_x1) + (uint32_t)(m_x20));")
        # 右移要先截到 32 位再移：64 位的值直接右移，高 32 位的比特会移进来
        self.assertEqual(m(instr(0, "lsr", "w5, w5, #4")),
                         "m_x5 = (uint64_t)(uint32_t)((uint32_t)(m_x5) >> 4);")
        self.assertEqual(m(instr(0, "mov", "w6, #48")), "m_x6 = (uint64_t)(uint32_t)(48);")
        self.assertEqual(lift._template(instr(0, "mov", "w6, #48")), ("cpp", "v_x6 = (uint64_t)(uint32_t)(48);"))
        # 64 位寄存器的指令不变
        self.assertEqual(m(instr(0, "add", "x27, x1, x20")), "m_x27 = m_x1 + m_x20;")

    def test_shape_tells_32_bit_registers_from_64_bit_ones(self):
        self.assertEqual(lift.shape(instr(0, "add", "w0, w1, w2")), "add wr, wr, wr")
        self.assertEqual(lift.shape(instr(0, "add", "x0, x1, x2")), "add r, r, r")
        self.assertEqual(lift.shape(instr(0, "ldr", "x1, [x0, w2, sxtw #3]")), "ldr r, [r, wr, sxtw #3]")


if __name__ == "__main__":
    unittest.main()
