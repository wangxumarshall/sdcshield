import pathlib
import tempfile
import unittest

from scripts.find_error import analyze, generate, kernel, lift, pressure, records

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
        self.assertRegex(generate.test_id_for("a"), r"^find_error_[0-9a-f]{8}$")
        self.assertNotEqual(generate.test_id_for("a"), generate.test_id_for("b"))

    def test_render_has_required_parts(self):
        s = spec()
        text = generate.render(s)
        self.assertIn(s.test_id, text)
        for needle in ("TEST_QUALITY_BETA", ".fracture_loop_count = -1", "random64()", "memcmp_or_fail(",
                       "#if !defined(__aarch64__)", '#include "find_error_inject.h"', "FIND_ERROR_INJECT",
                       "find_busiest_group+0x140/0xb60", "TEST_LOOP(test, 1 << 14)"):
            self.assertIn(needle, text)
        self.assertIn('asm volatile("ldr %0, [%1, %w2, sxtw #3]"', text)

    def test_render_keeps_asm_and_model_on_separate_buffers_sets(self):
        text = generate.render(spec())
        # 钉住的指令操作 bufs_a，纯 C++ 模型操作 bufs_b，两边数据相同；出错时两边不一致
        self.assertIn("state->bufs_a[", text)
        self.assertIn("state->bufs_b[", text)
        self.assertIn("m_x20 = *(uint64_t *)(uintptr_t)(m_x0 + ((int64_t)(int32_t)m_x25 << 3));", text)
        self.assertIn("state->actual[0] = v_x20;", text)
        self.assertIn("state->expected[0] = m_x20;", text)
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
        self.assertIn("find_error P2: composed address", text)
        self.assertIn("std::chrono::duration<double>(20.0)", text)

    def test_meson_and_write(self):
        m = generate.render_meson(["a.cpp", "b.cpp"])
        self.assertIn("if host_machine.cpu_family() == 'aarch64'", m)
        self.assertIn("'tests_find_error'", m)
        self.assertIn("sandstone_tests += [", m)
        self.assertIn("'a.cpp',", m)
        empty = generate.render_meson([])
        self.assertNotIn("static_library", empty)
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "tests/cpu").mkdir(parents=True)
        (d / "tests/cpu/meson.build").write_text("# x\n")
        paths = generate.write_tests(d, [spec(), spec()])
        self.assertEqual(len(paths), 1)
        self.assertTrue((d / "tests/cpu/find_error/meson.build").exists())
        self.assertEqual((d / "tests/cpu/meson.build").read_text().count("subdir('find_error')"), 1)
        generate.write_tests(d, [spec(), spec()])
        self.assertEqual((d / "tests/cpu/meson.build").read_text().count("subdir('find_error')"), 1)
        generate.write_inject_header(d, True)
        self.assertIn("#define FIND_ERROR_INJECT 1", (d / "tests/cpu/find_error/find_error_inject.h").read_text())
        generate.write_inject_header(d, False)
        self.assertNotIn("define", (d / "tests/cpu/find_error/find_error_inject.h").read_text())

    def test_write_keeps_untouched_files_and_covers_cwd_without_meson(self):
        d = pathlib.Path(tempfile.mkdtemp())
        paths = generate.write_tests(d, [spec()])
        self.assertEqual(len(paths), 1)
        self.assertTrue((d / "tests/cpu/meson.build").read_text().strip().endswith("subdir('find_error')"))
        before = paths[0].stat().st_mtime_ns
        generate.write_tests(d, [spec()])
        self.assertEqual(paths[0].stat().st_mtime_ns, before)      # 内容相同不重写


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
