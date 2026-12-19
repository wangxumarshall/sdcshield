import pathlib
import re
import tempfile
import unittest

from sdc_fuzzing import analyze, generate, kernel, lift, pressure, records

FX = pathlib.Path(__file__).parent / "fixtures"


def fake_run(argv, timeout=120):
    if argv[0] == "nm":
        return (FX / "nm_sample.txt").read_text()
    return (FX / "find_busiest_group.asm").read_text()


def spec():
    k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)
    a = analyze.analyze_record(records.parse((FX / "oops_block.txt").read_text(), pathlib.Path("d"))[0], k)
    return generate.spec_from_lift(a, lift.lift_window(a), pressure.PressureConfig())


class GenerateTest(unittest.TestCase):
    def test_id_is_stable(self):
        self.assertEqual(generate.test_id_for("a"), generate.test_id_for("a"))
        self.assertRegex(generate.test_id_for("a"), r"^sdc_fuzzing_[0-9a-f]{8}$")
        self.assertNotEqual(generate.test_id_for("a"), generate.test_id_for("b"))

    def test_render_has_required_parts(self):
        s = spec()
        text = generate.render(s)
        self.assertIn(s.test_id, text)
        for needle in ("TEST_QUALITY_BETA", ".fracture_loop_count = -1", "random64()", "memcmp_or_fail(",
                       "#if !defined(__aarch64__)", '#include "sdc_fuzzing_inject.h"', "SDC_FUZZING_INJECT",
                       "find_busiest_group+0x140/0xb60", "TEST_LOOP(test, 1 << 14)"):
            self.assertIn(needle, text)
        self.assertIn('asm volatile("ldr %0, [%1, %w2, sxtw #3]"', text)

    def test_render_keeps_asm_and_model_on_separate_buffers_sets(self):
        text = generate.render(spec())
        # 钉住的指令操作 bufs_a，纯 C++ 模型操作 bufs_b，两边数据相同；出错时两边不一致
        self.assertIn("state->bufs_a[", text)
        self.assertIn("state->bufs_b[", text)
        self.assertIn("m_x20 = *(uint64_t *)(uintptr_t)(m_x0 + ((int64_t)(int32_t)m_x25 << 3));", text)
        self.assertIn("state->actual[0] = fe_normalize(v_x20, state->bufs_a);", text)
        self.assertIn("state->expected[0] = fe_normalize(m_x20, state->bufs_b);", text)
        # 指针类的结果按“第几个缓冲区、偏移多少”归一化后再比：两条路径的缓冲区基址不同，
        # 直接比原值会永远不相等
        self.assertIn("uint64_t fe_composed = fe_normalize(v_x27, state->bufs_a);", text)
        self.assertIn("uint64_t fe_expected = fe_normalize(m_x27, state->bufs_b);", text)
        self.assertNotIn("uint64_t fe_composed = v_x27;", text)
        # 先显式调用标准比较函数，再调用框架宏报告细节：预载的替换程序才能拦到这次比较
        self.assertIn("if (memcmp(state->actual, state->expected, state->bytes) != 0)", text)

    def test_inputs_stay_inside_buffers(self):
        text = generate.render(spec())
        self.assertIn("random64() & 0x3f", text)          # 索引寄存器取小值
        # 缓冲区里的值都很小，按它们算出的地址不会越界
        self.assertIn("random64() & FE_SMALL_VALUE", text)
        self.assertIn("FE_SMALL_VALUE = 0x7ff8", text)
        self.assertIn("aligned_alloc(65536, FE_BUF_BYTES)", text)   # 缓冲区按 64 KB 对齐、64 KB 大小
        self.assertIn("FE_BUF_BYTES = 65536", text)

    def test_pressure_modules_are_attached(self):
        s = spec()
        self.assertEqual(s.origin["压力模块"], "P1 连续写入 4 次；P2 地址比对 4 次；P3 比较间隔 20.0 秒")
        text = generate.render(s)
        self.assertIn('asm volatile("str %0, [%1]"', text)
        self.assertIn("sdc-fuzzing P2: composed address", text)
        self.assertIn("std::chrono::duration<double>(20.0)", text)

    def test_meson_and_write(self):
        m = generate.render_meson(["a.cpp", "b.cpp"])
        self.assertIn("if host_machine.cpu_family() == 'aarch64'", m)
        self.assertIn("'tests_sdc_fuzzing'", m)
        self.assertIn("sandstone_tests += [", m)
        self.assertIn("'a.cpp',", m)
        empty = generate.render_meson([])
        self.assertNotIn("static_library", empty)
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "tests/cpu").mkdir(parents=True)
        (d / "tests/cpu/meson.build").write_text("# x\n")
        paths = generate.write_tests(d, [spec(), spec()])
        self.assertEqual(len(paths), 1)
        self.assertTrue((d / "tests/cpu/sdc_fuzzing/meson.build").exists())
        self.assertEqual((d / "tests/cpu/meson.build").read_text().count("subdir('sdc_fuzzing')"), 1)
        generate.write_tests(d, [spec(), spec()])
        self.assertEqual((d / "tests/cpu/meson.build").read_text().count("subdir('sdc_fuzzing')"), 1)
        generate.write_inject_header(d, True)
        self.assertIn("#define SDC_FUZZING_INJECT 1", (d / "tests/cpu/sdc_fuzzing/sdc_fuzzing_inject.h").read_text())
        generate.write_inject_header(d, False)
        self.assertNotIn("define", (d / "tests/cpu/sdc_fuzzing/sdc_fuzzing_inject.h").read_text())

    def test_write_keeps_untouched_files_and_covers_cwd_without_meson(self):
        d = pathlib.Path(tempfile.mkdtemp())
        paths = generate.write_tests(d, [spec()])
        self.assertEqual(len(paths), 1)
        self.assertTrue((d / "tests/cpu/meson.build").read_text().strip().endswith("subdir('sdc_fuzzing')"))
        before = paths[0].stat().st_mtime_ns
        generate.write_tests(d, [spec()])
        self.assertEqual(paths[0].stat().st_mtime_ns, before)      # 内容相同不重写


class ShapeAndDedupTest(unittest.TestCase):
    def test_pinned_instruction_shapes_are_recorded_for_the_instruction_check(self):
        generated = spec()
        self.assertEqual(generate.instruction_shapes(generated),
                         ["ldr r, [r, r, sxtw #3]", "add r, r, r", "ldr r, [r, #288]"])

    def test_sequences_differing_only_in_register_numbers_share_one_test(self):
        first = spec_for([("ldr", "x3, [x3, x2]"), ("ldr", "x1, [x3]")])
        second = spec_for([("ldr", "x5, [x5, x4]"), ("ldr", "x6, [x5]")])
        self.assertEqual(first.test_id, second.test_id)


class ReadBeforeWriteTest(unittest.TestCase):
    def test_register_read_before_it_is_written_is_an_input(self):
        # ldr x3, [x3, x2] 既读又写 x3：x3 必须先有一份输入数据（指向缓冲区），不能从 0 开始
        analysis = analyze.Analysis(record=records.Record(kind=records.RecKind.OOPS,
                                                          source=pathlib.Path("d"), line_no=1))
        load = kernel.Instr(addr=0, mnemonic="ldr", operands="x3, [x3, x2]", raw="")
        lifted = lift.LiftResult("ok", "", [lift.LiftItem(load, "pinned", lift._template(load)[1],
                                                         ["x3", "x2"])])
        text = generate.render(generate.spec_from_lift(analysis, lifted, pressure.PressureConfig()))
        self.assertEqual(text.count("uint64_t v_x3 = reinterpret_cast<uint64_t>(state->bufs_a[0]);"), 1)
        self.assertNotIn("uint64_t v_x3 = 0;", text)
        self.assertIn("random64() & 0x3f", text)              # x2 是索引寄存器


def spec_for(operands_list):
    """按给定的指令（助记符和操作数）拼一个转写结果，返回用例规格。"""
    analysis = analyze.Analysis(record=records.Record(kind=records.RecKind.OOPS,
                                                      source=pathlib.Path("d"), line_no=1))
    items = []
    for mnemonic, operands in operands_list:
        instr = kernel.Instr(addr=0, mnemonic=mnemonic, operands=operands, raw="")
        items.append(lift.LiftItem(instr, "pinned", lift._template(instr)[1], lift.reads(instr)))
    return generate.spec_from_lift(analysis, lift.LiftResult("ok", "", items), pressure.PressureConfig())


class PointerChainTest(unittest.TestCase):
    def test_loaded_value_used_as_pointer_gets_pointer_filled_buffer(self):
        # 真实序列 ldr x3,[x3,x2]; ldr x1,[x3]：第一次装载得到的值要当指针用，
        # 它所在的缓冲区必须填合法的指针，而不是小数值
        spec = spec_for([("ldr", "x3, [x3, x2]"), ("ldr", "x1, [x3]")])
        self.assertEqual(spec.pointer_buffers, [True])
        text = generate.render(spec)
        self.assertIn("FE_POINTER_BUFFERS", text)

    def test_loaded_value_used_as_offset_gets_small_values(self):
        generated = spec()                 # find_busiest_group：x20 装进来后参与地址加法
        self.assertEqual(generated.pointer_buffers, [False, False])
        self.assertIn("random64() & FE_SMALL_VALUE", generate.render(generated))

    def test_same_buffer_cannot_hold_both_pointers_and_offsets(self):
        with self.assertRaisesRegex(ValueError, "既当指针又当偏移"):
            spec_for([("ldr", "x3, [x0, x2]"), ("ldr", "x1, [x3]"), ("ldr", "x4, [x0]"),
                      ("add", "x5, x6, x4"), ("ldr", "x7, [x5]")])

    def test_plain_register_offset_is_a_multiple_of_eight(self):
        # ldr x3, [x3, x2] 里的 x2 是按字节的偏移量（不带移位）：必须是 8 的倍数，
        # 否则会读到跨在两个指针之间的数据，接着解引用就会段错误
        spec = spec_for([("ldr", "x3, [x3, x2]"), ("ldr", "x1, [x3]")])
        text = generate.render(spec)
        self.assertIn("uint64_t v_x2 = random64() & 0x3f8;", text)

    def test_shifted_index_stays_small(self):
        generated = spec()                 # find_busiest_group：w25 sxtw #3，由指令自己放大 8 倍
        self.assertIn("uint64_t v_x25 = random64() & 0x3f;", generate.render(generated))

    def test_pointer_result_is_compared_by_position(self):
        spec = spec_for([("ldr", "x3, [x3, x2]"), ("ldr", "x1, [x3]")])
        text = generate.render(spec)
        self.assertIn("state->actual[0] = fe_normalize(v_x3, state->bufs_a);", text)
        self.assertIn("state->expected[0] = fe_normalize(m_x3, state->bufs_b);", text)


class PairStoreTest(unittest.TestCase):
    """0104 记录 1 的形状：出错指令 ldr w23, [x0, #24] 之前是一条成对存储 stp x23, x24, [sp, #48]。"""

    def test_model_writes_both_registers_and_every_variable_is_used(self):
        text = generate.render(spec_for([("stp", "x23, x24, [sp, #48]"), ("ldr", "w23, [x0, #24]")]))
        self.assertIn('asm volatile("stp %0, %1, [%2, #48]"', text)
        self.assertIn("*(uint64_t *)(uintptr_t)(m_sp + 48) = m_x23;", text)
        self.assertIn("*(uint64_t *)(uintptr_t)(m_sp + 56) = m_x24;", text)
        # 声明出来的每个变量都要被读到：没用到的变量会带来编译警告，第一道验证就会拦下整个用例
        for name in sorted(set(re.findall(r"uint64_t ([vm]_\w+) =", text))):
            self.assertGreater(len(re.findall(rf"\b{name}\b", text)), 1, f"变量 {name} 声明后没有被使用")


class StaleFileTest(unittest.TestCase):
    def test_stale_generated_files_are_removed_but_hand_written_ones_are_kept(self):
        d = pathlib.Path(tempfile.mkdtemp())
        generated = spec()
        generate.write_tests(d, [generated])
        stale = d / generate.GEN_DIR / f"{generated.test_id}.cpp"
        self.assertTrue(stale.exists())
        hand_written = d / generate.GEN_DIR / "sdc_fuzzing_00000001.cpp"
        hand_written.write_text("// 手写的测试，不是 sdc_fuzzing 生成的\n")
        removed = generate.remove_stale(d, keep_ids=[])
        self.assertEqual([path.name for path in removed], [f"{generated.test_id}.cpp"])
        self.assertFalse(stale.exists())
        self.assertTrue(hand_written.exists())                 # 不是程序生成的文件不动
        self.assertEqual(generate.remove_stale(d, keep_ids=[]), [])


class NegativeControlsTest(unittest.TestCase):
    def test_render_without_compare_or_sequence_is_rejected(self):
        s = spec()
        s.check = ""
        with self.assertRaisesRegex(ValueError, "缺少黄金值比较"):
            generate.render(s)
        s = spec()
        s.body = ""
        with self.assertRaisesRegex(ValueError, "负载为空"):
            generate.render(s)


if __name__ == "__main__":
    unittest.main()
