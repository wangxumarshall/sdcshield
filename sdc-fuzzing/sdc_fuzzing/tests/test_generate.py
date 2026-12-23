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
                         ["ldr r, [r, wr, sxtw #3]", "add r, r, r", "ldr r, [r, #288]"])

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


class ResultSlotTest(unittest.TestCase):
    def test_results_overlapping_the_pressure_module_are_refused(self):
        # 压力模块 P1 从第 32 个槽位开始写，并且同时写真实值和黄金值。指令序列的结果如果也落在
        # 这之后的槽位里，就会被 P1 写成两边相同的值，不再受到检查——这样的序列不能生成用例
        with self.assertRaisesRegex(ValueError, "槽位"):
            spec_for([("ldr", "x1, [x0, #8]")] * 33)
        spec_for([("ldr", "x1, [x0, #8]")] * 32)         # 正好用满前 32 个槽位时可以


class ScaledIndexBoundTest(unittest.TestCase):
    def test_loaded_offsets_are_bounded_by_the_largest_index_scale(self):
        # 从缓冲区读出的值后面被当作按比例放大的索引：0x7ff8 左移 3 位是 0x3ffc0，超出了 64 KB 的缓冲区。
        # 缓冲区里的值要按放大的倍数相应变小，按它算出的地址才不会越界
        spec = spec_for([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")])
        self.assertIn("constexpr uint64_t FE_SMALL_VALUE = 0xfff;", generate.render(spec))
        # 没有按比例放大的索引时，维持原来的上限
        spec = spec_for([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8]")])
        self.assertIn("constexpr uint64_t FE_SMALL_VALUE = 0x7ff8;", generate.render(spec))


class MetadataEscapingTest(unittest.TestCase):
    def test_control_characters_in_metadata_stay_inside_the_comment(self):
        # 来源信息里有取自日志和文件名的文字。文件名里带有换行时，换行后面的内容会变成真正的代码，
        # 被编译进用例并运行——写进行注释的文字里，换行和其他控制字符一律换成空格
        spec = spec_for([("ldr", "x0, [x1, #264]")])
        spec.origin["来源文件"] = "a.txt\rint fe_injected(void);\n"
        text = generate.render(spec)
        self.assertNotIn("\nint fe_injected(void);", text)
        self.assertIn("// 来源文件：a.txt int fe_injected(void); \n", text)

    def test_quotes_in_the_description_are_escaped(self):
        spec = spec_for([("ldr", "x0, [x1, #264]")])
        spec.title = '带 "引号" 的标题\\'
        text = generate.render(spec)
        self.assertIn('"带 \\"引号\\" 的标题\\\\: ', text)


class PressureKnobBoundTest(unittest.TestCase):
    def test_too_many_stores_are_refused(self):
        # 压力模块 P1 从第 32 个槽位开始写，两组各写 stores+1 个槽位；比较缓冲区一共只有 512 个槽位。
        # --stores 取得过大时写入会超出缓冲区，必须拒绝，而不是生成一个会越界写的用例
        with self.assertRaisesRegex(ValueError, "stores"):
            generate.spec_from_lift(analyze.Analysis(record=records.Record(kind=records.RecKind.OOPS,
                                                                         source=pathlib.Path("d"), line_no=1)),
                                    lift.LiftResult("ok", "", []),
                                    pressure.PressureConfig(stores=480))
        spec_for([("ldr", "x0, [x1, #264]")])      # 默认的 4 次可以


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

    def test_store_of_buffer_addresses_makes_destination_compared_by_position(self):
        # 0104 记录 1：stp x23, x24, [sp, #48] 存进去的是另外两个缓冲区的地址。两条路径的缓冲区基址不同，
        # 逐字节比较这个缓冲区必然不同；必须按“第几个缓冲区、区内偏移”比较，存入的地址可能指向别的缓冲区
        spec = spec_for([("stp", "x23, x24, [sp, #48]"), ("ldr", "w23, [x0, #24]")])
        self.assertEqual(spec.pointer_buffers[0], True)
        text = generate.render(spec)
        self.assertIn("fe_normalize(state->bufs_a[index][slot], state->bufs_a)", text)
        self.assertIn("fe_normalize(state->bufs_b[index][slot], state->bufs_b)", text)

    def test_store_destination_cannot_also_supply_offsets(self):
        # 同一个缓冲区既被存入地址、又要提供小的偏移量：装出来的偏移会是一个地址，计算地址时越界。拒绝生成
        with self.assertRaisesRegex(ValueError, "既当指针又当偏移"):
            spec_for([("stp", "x23, x24, [sp, #48]"), ("ldr", "x20, [sp, #16]"), ("ldr", "x5, [x6, x20]")])

    def test_store_of_loaded_pointer_makes_destination_compared_by_position(self):
        spec = spec_for([("ldr", "x3, [x1, #8]"), ("ldr", "x4, [x3]"), ("str", "x3, [x6]")])
        self.assertEqual(spec.pointer_buffers, [True, True])  # x1 的缓冲区：装出来的值要当指针用；
                                                              # x6 的缓冲区：存进去的是装出来的指针


def description_line(text):
    return next(line for line in text.splitlines() if "压力模块" in line and "DECLARE_TEST" not in line and '"' in line)


class GeneratedTextTest(unittest.TestCase):
    """生成文件里的文字必须与用例的实际内容一致（0104 实测：花括号成对出现、描述写着没有接入的 P2、
    文件头写着并没有钉进用例的嫌疑指令）。"""

    def test_no_doubled_braces(self):
        for text in (generate.render(spec()), generate.render(spec_for([("ldr", "x0, [x1, #264]")]))):
            self.assertNotIn("{{", text)
            self.assertNotIn("}}", text)

    def test_description_names_what_is_pinned(self):
        # 有确认的嫌疑指令：钉住的是嫌疑指令到出错指令的序列；没有时钉住的是出错指令所在的代码段，说法要跟着变
        self.assertIn("嫌疑指令序列的钉住版本", description_line(generate.render(spec())))
        self.assertIn("出错指令所在代码段的钉住版本",
                      description_line(generate.render(spec_for([("ldr", "x0, [x1, #264]")]))))

    def test_description_lists_only_attached_modules(self):
        self.assertIn("带 P1/P2/P3 压力模块", description_line(generate.render(spec())))      # 有地址比对
        line = description_line(generate.render(spec_for([("ldr", "x0, [x1, #264]")])))      # 没有地址比对
        self.assertIn("带 P1/P3 压力模块", line)
        self.assertNotIn("P2", line)

    def test_header_says_when_suspect_is_not_pinned(self):
        # 嫌疑指令与出错指令之间隔着调用：转写时被丢弃，文件头不能仍然把它写成已经钉住的嫌疑指令
        store = kernel.Instr(addr=0x100, mnemonic="ldr", operands="x20, [x0]", raw="")
        call = kernel.Instr(addr=0x104, mnemonic="bl", operands="ffff8000807459d0 <_find_next_and_bit>", raw="")
        victim = kernel.Instr(addr=0x108, mnemonic="ldr", operands="x23, [x27, #288]", raw="")
        analysis = analyze.Analysis(record=records.Record(kind=records.RecKind.OOPS, source=pathlib.Path("d"), line_no=1),
                                    victim=analyze.Victim(addr=0x108, symbol="f", frame="f+0x8/0x10", how="pc"),
                                    window=[store, call, victim])
        analysis.suspects = [analyze.Suspect(addr=0x100, instr=store, bad_reg="x20", bad_value=0,
                                             writer_kind="load", reason="r", rank=1)]
        spec_ = generate.spec_from_lift(analysis, lift.lift_window(analysis), pressure.PressureConfig())
        self.assertTrue(spec_.origin["嫌疑指令"].startswith("0x100 ldr x20, [x0]"))
        self.assertIn("没有钉进用例", spec_.origin["嫌疑指令"])
        # 嫌疑指令确实在用例里时，不加这句
        pinned = spec()
        self.assertIn("0xffff80008013ae3c ldr x20, [x0, w25, sxtw #3]", pinned.origin["嫌疑指令"])
        self.assertNotIn("没有钉进用例", pinned.origin["嫌疑指令"])

    def test_header_names_the_dump_directory(self):
        victim = kernel.Instr(addr=0x108, mnemonic="ldr", operands="x0, [x1, #264]", raw="")
        analysis = analyze.Analysis(record=records.Record(
            kind=records.RecKind.OOPS, line_no=2709,
            source=pathlib.Path("/home/sdc/vmcore/127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt")),
            victim=analyze.Victim(addr=0x108, symbol="f", frame="f+0x8/0x10", how="pc"), window=[victim])
        spec_ = generate.spec_from_lift(analysis, lift.lift_window(analysis), pressure.PressureConfig())
        self.assertIn("// 来源文件：127.0.0.1-2026-11-26-22:14:09/vmcore-dmesg.txt", generate.render(spec_))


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


def spec_rw(operands_list, recipe=False, widen=False):
    """按给定的指令拼一个转写结果，返回带触发条件（recipe）或 16 字节读取版本（widen）的用例规格。"""
    analysis = analyze.Analysis(record=records.Record(kind=records.RecKind.OOPS,
                                                      source=pathlib.Path("d"), line_no=1))
    items = []
    for mnemonic, operands in operands_list:
        instr = kernel.Instr(addr=0, mnemonic=mnemonic, operands=operands, raw="")
        items.append(lift.LiftItem(instr, "pinned", lift._template(instr)[1], lift.reads(instr)))
    return generate.spec_from_lift(analysis, lift.LiftResult("ok", "", items), pressure.PressureConfig(),
                                   recipe=recipe, widen=widen)


ALL_SMALL = "FE_RANDOM_BUFFERS[FE_MAX_BUFS] = {false, false, false, false, false, false, false, false};"


class RecipeAndWidenTest(unittest.TestCase):
    """触发条件（随机数据、循环开头的读取、运算轮换、连续写两次）和 16 字节读取版本。"""

    def test_without_recipe_nothing_changes(self):
        text = generate.render(spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")]))
        self.assertIn(ALL_SMALL, text)
        for absent in ("fe_round", "fe_dead", "fe_vec", "v_src2", "state->stores[0]"):
            self.assertNotIn(absent, text)

    def test_buffer_that_only_supplies_data_gets_random_values(self):
        # x8 从 x0 的缓冲区读出，后来被当作地址的一部分：x0 的缓冲区必须保持小数值。
        # x2 读回后不再使用，是最后的数据：x20 的缓冲区只提供数据，填完整的 64 位随机数
        text = generate.render(spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")], recipe=True))
        self.assertIn("FE_RANDOM_BUFFERS[FE_MAX_BUFS] = {false, true, false, false, false, false, false, false};",
                      text)
        self.assertIn("if (FE_RANDOM_BUFFERS[index]) {", text)
        self.assertIn("state->bufs_a[index][slot] = random64();", text)

    def test_buffer_supplying_an_address_stays_small(self):
        # 读出的值直接被当作下一次装载的基址：供给它的缓冲区不能填随机数
        text = generate.render(spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x8]")], recipe=True))
        self.assertIn(ALL_SMALL, text)

    def test_buffer_supplying_both_address_and_data_stays_small(self):
        # 同一个缓冲区既提供偏移量（x9）又提供最后的数据（x3）：必须保持小数值
        text = generate.render(spec_rw([("ldr", "x9, [x0]"), ("add", "x10, x0, x9"),
                                        ("ldr", "x3, [x10]"), ("ldr", "x4, [x0]")], recipe=True))
        self.assertIn(ALL_SMALL, text)

    def test_recipe_adds_dead_load_rotation_and_double_store(self):
        spec = spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")], recipe=True)
        text = generate.render(spec)
        self.assertIn("uint64_t fe_round = 0;", spec.prelude)
        body = spec.body
        self.assertTrue(body.startswith("        ++fe_round;"))                    # 循环开头的读取在最前面
        self.assertIn('asm volatile("ldr %0, [%1]" : "=r"(fe_dead) : "r"(state->actual) : "memory");', body)
        for mnemonic in ("add", "eor", "and", "orr"):
            self.assertIn(f'asm volatile("{mnemonic} %0, %1, %2" : "=r"(v_rot) : "r"(v_x2), "r"(v_src2));', body)
        self.assertEqual(body.count('asm volatile("str %0, [%1]" : : "r"(v_rot), "r"(&state->stores['), 2)
        self.assertIn("memcmp_or_fail(state->stores, state->stores_expected, 2,", spec.extra_check)
        # 运算的第二个来源是从随机数据缓冲区读出的：钉住的一路从 bufs_a 读，模型从 bufs_b 读
        self.assertIn('"r"(&state->bufs_a[1][fe_round & 0x3ff]) : "memory");', body)
        self.assertIn("uint64_t m_src2 = state->bufs_b[1][fe_round & 0x3ff];", body)

    def test_recipe_without_a_data_load_adds_nothing(self):
        # 读回的值最后都被存进内存（没有只作为数据的装载）：不加运算轮换，也没有循环开头的读取
        spec = spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x8]"), ("str", "x2, [x1]")], recipe=True)
        self.assertNotIn("fe_round", spec.prelude)
        self.assertEqual(spec.extra_check, "")
        self.assertNotIn("fe_dead", spec.body)

    def test_widen_turns_the_data_load_into_a_16_byte_load(self):
        # 序列：读出偏移量 x9，按它算出地址，再读出数据 x3。只有最后这次读取加宽
        scalar = spec_rw([("ldr", "x9, [x0]"), ("add", "x10, x1, x9"), ("ldr", "x3, [x10, #8]")])
        wide = spec_rw([("ldr", "x9, [x0]"), ("add", "x10, x1, x9"), ("ldr", "x3, [x10, #8]")], widen=True)
        self.assertNotEqual(scalar.test_id, wide.test_id)
        self.assertIn("16 字节读取版本", wide.title)
        self.assertIn("，16 字节读取版本", wide.kind_label)
        self.assertEqual(wide.includes, "#include <arm_neon.h>")
        self.assertIn('asm volatile("ldr %q0, [%1]" : "=w"(fe_vec2) : "r"(fe_addr2) : "memory");', wide.body)
        self.assertIn("uint64_t fe_addr2 = v_x10 + 8;", wide.body)
        self.assertIn("uint64_t v_x3_hi = vgetq_lane_u64(fe_vec2, 1);", wide.body)
        self.assertIn("uint64_t m_x3_hi = *(uint64_t *)(uintptr_t)((m_x10 + 8) + 8);", wide.body)
        # 偏移量的读取保持原样
        self.assertIn('asm volatile("ldr %0, [%1]" : "=r"(v_x9) : "r"(v_x0) : "memory");', wide.body)
        # 两个 64 位数都参与比较
        self.assertIn("fe_normalize(v_x3, state->bufs_a)", wide.body)
        self.assertIn("fe_normalize(v_x3_hi, state->bufs_a)", wide.body)
        self.assertIn("fe_normalize(m_x3_hi, state->bufs_b)", wide.body)
        # 没有加宽时这些都不出现
        for absent in ("%q0", "fe_vec", "v_x3_hi"):
            self.assertNotIn(absent, generate.render(scalar))

    def test_widened_load_is_checked_by_the_16_byte_load_shape(self):
        # 加宽的装载在用例里换成了 16 字节读取：要核对的形状也要换，否则反汇编里找不到原来的 8 字节形状
        scalar = spec_rw([("ldr", "x9, [x0]"), ("add", "x10, x1, x9"), ("ldr", "x3, [x10, #288]")])
        wide = spec_rw([("ldr", "x9, [x0]"), ("add", "x10, x1, x9"), ("ldr", "x3, [x10, #288]")], widen=True)
        self.assertEqual(scalar.instr_shapes, ["ldr r, [r]", "add r, r, r", "ldr r, [r, #288]"])
        self.assertEqual(wide.instr_shapes, ["ldr r, [r]", "add r, r, r", "ldr r, [r]"])

    def test_sequence_without_a_data_load_is_not_widened(self):
        # 读回的值被后面的存储使用，没有只作为数据的装载：没有可以加宽的指令
        sequence = [("ldr", "x8, [x0]"), ("ldr", "x2, [x8]"), ("str", "x2, [x1]")]
        wide = spec_rw(sequence, widen=True)
        self.assertNotIn("%q0", wide.body)
        self.assertFalse(generate.has_widenable_load(_lifted(sequence)))
        # 基址带写回、一次装载两个寄存器的指令不能加宽
        self.assertFalse(lift.is_plain_load64(kernel.Instr(0, "ldr", "x2, [x8, #8]!", "")))
        self.assertFalse(lift.is_plain_load64(kernel.Instr(0, "ldp", "x2, x3, [x20]", "")))
        self.assertFalse(lift.is_plain_load64(kernel.Instr(0, "ldr", "x2, [x2, #8]", "")))   # 目的与基址是同一个寄存器
        self.assertTrue(lift.is_plain_load64(kernel.Instr(0, "ldr", "x2, [x20, x8, lsl #3]", "")))

    def test_has_widenable_load(self):
        items = [("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")]
        self.assertTrue(generate.has_widenable_load(_lifted(items)))
        # 最后一条指令读回的值不再被使用，它就是只作为数据的装载
        self.assertTrue(generate.has_widenable_load(_lifted([("ldr", "x8, [x0]"), ("ldr", "x2, [x8]")])))
        self.assertFalse(generate.has_widenable_load(_lifted([("ldp", "x2, x3, [x20]")])))


def _lifted(operands_list):
    items = []
    for mnemonic, operands in operands_list:
        instr = kernel.Instr(addr=0, mnemonic=mnemonic, operands=operands, raw="")
        items.append(lift.LiftItem(instr, "pinned", lift._template(instr)[1], lift.reads(instr)))
    return lift.LiftResult("ok", "", items)


class AddressBoundTest(unittest.TestCase):
    def test_large_immediate_leaves_room_for_a_16_byte_load(self):
        # 立即数很大时，按原上限算出的地址会超出缓冲区：上限要相应减小，并给一次读取 16 个字节留出位置
        spec = spec_rw([("ldr", "x2, [x20, #60000]")])
        self.assertEqual(spec.small_value, hex(65536 - 16 - 60000))
        # 立即数不大时维持原来的上限
        self.assertEqual(spec_rw([("ldr", "x2, [x20, #288]")]).small_value, "0x7ff8")
        self.assertEqual(spec_rw([("ldr", "x8, [x0]"), ("ldr", "x2, [x20, x8, lsl #3]")]).small_value, "0xfff")

