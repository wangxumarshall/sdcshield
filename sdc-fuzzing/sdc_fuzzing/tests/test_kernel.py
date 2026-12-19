import os
import pathlib
import tempfile
import unittest
from unittest import mock

from sdc_fuzzing import kernel

FX = pathlib.Path(__file__).parent / "fixtures"


def fake_run(argv, timeout=120):
    if argv[0] == "nm":
        return (FX / "nm_sample.txt").read_text()
    if argv[0] == "objdump":
        return (FX / "objdump_sample.txt").read_text()
    raise AssertionError(argv)


class KernelTest(unittest.TestCase):
    def setUp(self):
        self.k = kernel.KernelImage(pathlib.Path("vmlinux"), run=fake_run)

    def test_symbol_resolve_range(self):
        self.assertEqual(self.k.symbol("find_busiest_group").addr, 0xFFFF80008013AD08)
        self.assertEqual(self.k.resolve("find_busiest_group+0x140/0xb60"), 0xFFFF80008013AE48)
        self.assertEqual(self.k.function_range(0xFFFF80008013AE48),
                         (0xFFFF80008013AD08, 0xFFFF80008013B868))
        with self.assertRaises(KeyError):
            self.k.symbol("no_such_fn")

    def test_disassemble(self):
        ins = self.k.disassemble(0xFFFF80008013AE0C, 0xFFFF80008013AE4C)
        self.assertEqual([i.mnemonic for i in ins], ["sxtw", "ldr", "add", "ldr"])
        self.assertEqual(ins[2].operands, "x27, x1, x20")


class DuplicateSymbolTest(unittest.TestCase):
    def test_frame_length_disambiguates_same_name_symbols(self):
        # 内核里有很多同名函数（不同编译单元里的静态函数）：用栈帧里的长度挑出正确的那一个
        nm = ("ffff800080000000 00000040 T type_show\n"
              "ffff800080100000 00000120 T type_show\n"
              "ffff800080200000 00000080 T other\n")
        image = kernel.KernelImage(pathlib.Path("vmlinux"), run=lambda argv, timeout=120: nm)
        self.assertEqual(image.resolve("type_show+0x10/0x120"), 0xFFFF800080100010)
        self.assertEqual(image.resolve("type_show+0x10/0x40"), 0xFFFF800080000010)
        self.assertEqual(image.function_range(0xFFFF800080100010), (0xFFFF800080100000, 0xFFFF800080100120))


class RunCmdTest(unittest.TestCase):
    def test_missing_tool_names_the_tool(self):
        with self.assertRaisesRegex(kernel.ToolError, "no-such-tool-xyz"):
            kernel.run_cmd(["no-such-tool-xyz", "--version"])

    def test_nonzero_exit(self):
        with self.assertRaisesRegex(kernel.ToolError, "objdump"):
            kernel.run_cmd(["objdump", "--definitely-not-an-option"])

    def test_output_with_invalid_utf8_is_replaced(self):
        out = kernel.run_cmd(["sh", "-c", "printf 'a\\347b\\n'"])
        self.assertEqual(out, "a�b\n")


class ReleaseTest(unittest.TestCase):
    def test_release_from_banner(self):
        def run(argv, timeout=120):
            return "  [1234]  Linux version 6.6.0-99.aarch64 #1 SMP\n" if argv[0] == "readelf" else ""
        self.assertEqual(kernel.KernelImage(pathlib.Path("vmlinux"), run=run).release(), "6.6.0-99.aarch64")

    def test_release_missing(self):
        self.assertIsNone(kernel.KernelImage(pathlib.Path("vmlinux"), run=lambda argv, timeout=120: "").release())


class FindVmlinuxTest(unittest.TestCase):
    def test_candidates(self):
        root = pathlib.Path(tempfile.mkdtemp())
        self.assertIsNone(kernel.find_vmlinux("6.6.0-1.aarch64", root=root))
        p = root / "usr/lib/debug/lib/modules/6.6.0-1.aarch64/vmlinux"
        p.parent.mkdir(parents=True)
        p.write_bytes(b"\x7fELF")
        self.assertEqual(kernel.find_vmlinux("6.6.0-1.aarch64", root=root), p)
        self.assertEqual(kernel.find_vmlinux(None, root=root), p)
        (p.parent.parent / "6.6.0-2.aarch64").mkdir()
        (p.parent.parent / "6.6.0-2.aarch64/vmlinux").write_bytes(b"\x7fELF")
        self.assertIsNone(kernel.find_vmlinux(None, root=root))



class BuildJobsTest(unittest.TestCase):
    """验证时的构建并行度必须与仓库的 scripts/build.sh 一致。0104 实测：ninja 默认的并行度是
    处理器数加 2（130 路），把一台 61 GB 内存的机器压进了交换区，一轮验证编译超过 20 分钟。"""

    def test_environment_variable_wins_when_valid(self):
        with mock.patch.dict(os.environ, {"SDC_BUILD_JOBS": "8"}):
            self.assertEqual(kernel.build_jobs(), "8")

    def test_invalid_value_falls_back_to_half_the_processors(self):
        for value in ("abc", "0", "", "-4"):
            with mock.patch.dict(os.environ, {"SDC_BUILD_JOBS": value}):
                self.assertEqual(kernel.build_jobs(), str(max(1, (os.cpu_count() or 4) // 2)), value)


if __name__ == "__main__":
    unittest.main()
