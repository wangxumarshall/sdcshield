import pathlib
import tempfile
import unittest

from sdc_fuzzing import generate, kernel, verify

YAML_PASS = "tests:\n- { test: sdc_fuzzing_abc, result: pass }\nexit: pass\n"
YAML_FAIL = "tests:\n- { test: sdc_fuzzing_abc, result: fail }\nexit: fail\n"


class FakeRun:
    """按命令返回预制输出。关键词按先后顺序匹配，同一个关键词的多次输出按调用顺序逐个取用。
    calls 记录每次调用的 (argv, env)。环境变量里要求写运行证据文件时，就像真实用例那样写进去。"""

    def __init__(self, script, evidence=None):
        self.script = [(key, list(outputs)) for key, outputs in script]
        self.calls = []
        self.evidence = evidence

    def __call__(self, argv, timeout=120, env=None):
        self.calls.append((argv, env))
        if self.evidence and env and env.get("SDC_FUZZING_EVIDENCE_FILE"):
            with open(env["SDC_FUZZING_EVIDENCE_FILE"], "a", encoding="utf-8") as handle:
                handle.write(f"sdc-fuzzing evidence: {self.evidence}=4096\n")
        for key, outputs in self.script:
            if key in argv:
                return outputs.pop(0) if outputs else ""
        return ""


def gates_for(script, **kwargs):
    repo = pathlib.Path(tempfile.mkdtemp())
    obj = repo / "builddir/tests/cpu/sdc_fuzzing/libtests_sdc_fuzzing.a.p/sdc_fuzzing_abc.cpp.o"
    obj.parent.mkdir(parents=True)
    obj.write_bytes(b"")
    spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={},
                             body=kwargs.pop("body", "x"),
                             final_extra=kwargs.pop("final_extra", ""),
                             check=generate.CHECK_STATEMENT, compare_bytes=4096,
                             entry_kind=kwargs.pop("entry_kind", "pinned"),
                             expect_instr=kwargs.pop("expect_instr", "ldr"),
                             instr_shapes=kwargs.pop("instr_shapes", ["ldr r, [r]"]))
    return verify.run_gates(repo, spec, run=FakeRun(script, evidence=kwargs.pop("evidence_written", None)),
                            check_user_time=kwargs.pop("check_user_time", False), **kwargs)

class InstructionShapeTest(unittest.TestCase):
    """验证门第六项必须逐条核对钉住的指令形状，不能只看助记符。"""

    LINES_RIGHT = ("ffff80008013ae3c:\tb9402260 \tldr\tx1, [x0, w2, sxtw #3]\n"
                   "ffff80008013ae44:\t8b140020 \tadd\tx0, x1, x2\n"
                   "ffff80008013ae48:\tf9409377 \tldr\tx23, [x23, #288]\n")
    LINES_WRONG = ("ffff80008013ae3c:\tb9402260 \tldr\tx1, [x0]\n"
                   "ffff80008013ae44:\t8b010000 \tadd\tx0, x1, x2\n"
                   "ffff80008013ae48:\tf9400340 \tldr\tx0, [x26]\n")

    def _gates(self, lines, shapes):
        return gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                          ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]), ("-d", [lines])],
                         entry_kind="pinned", expect_instr="ldr", instr_shapes=shapes)

    def test_all_shapes_present_passes(self):
        shapes = ["ldr r, [r, wr, sxtw #3]", "add r, r, r", "ldr r, [r, #288]"]
        g = self._gates(self.LINES_RIGHT, shapes)
        self.assertTrue(g[5].ok, g[5].detail)

    def test_sequence_replaced_by_plain_cpp_fails(self):
        # 用例里还有别的 ldr 和 add，但嫌疑指令序列那三条已经不在：必须拦下
        shapes = ["ldr r, [r, wr, sxtw #3]", "add r, r, r", "ldr r, [r, #288]"]
        g = self._gates(self.LINES_WRONG, shapes)
        self.assertFalse(g[5].ok)
        self.assertIn("ldr r, [r, wr, sxtw #3]", g[5].detail)

    def test_each_pinned_instruction_must_be_present_in_order(self):
        # 钉住两条形状相同的指令，反汇编里只有一条：不能算通过。只核对“出现过”的时候，一条就能顶两条
        lines = "ffff80008013ae3c:\tb9400000 \tldr\tx1, [x0]\nffff80008013ae44:\t8b010000 \tadd\tx0, x1, x2\n"
        g = self._gates(lines, ["ldr r, [r]", "add r, r, r", "ldr r, [r]"])
        self.assertFalse(g[5].ok)
        self.assertEqual(g[5].detail.count("ldr r, [r]"), 1)
        # 顺序颠倒也不能通过
        lines = "ffff80008013ae3c:\t8b010000 \tadd\tx0, x1, x2\nffff80008013ae44:\tb9400000 \tldr\tx1, [x0]\n"
        g = self._gates(lines, ["ldr r, [r]", "add r, r, r"])
        self.assertFalse(g[5].ok)
        # 钉住的指令之间隔着别的指令是允许的
        lines = "ffff80008013ae3c:\tb9400000 \tldr\tx1, [x0]\nffff80008013ae40:\td503201f \tnop\n" \
                "ffff80008013ae44:\t8b010000 \tadd\tx0, x1, x2\n"
        g = self._gates(lines, ["ldr r, [r]", "add r, r, r"])
        self.assertTrue(g[5].ok, g[5].detail)

    def test_missing_shapes_fails(self):
        g = self._gates(self.LINES_RIGHT, [])
        self.assertFalse(g[5].ok)


class EntryGateTest(unittest.TestCase):
    def test_v6_needs_evidence(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS])],
                      entry_kind="entry", expect_instr=None, evidence="bytes_read", body="state->bytes_read += 1;",
                      evidence_written="bytes_read")
        self.assertTrue(g[5].ok, g[5].detail)

    def test_v6_fails_without_evidence_line(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS])],
                      entry_kind="entry", expect_instr=None, evidence="bytes_read", body="state->bytes_read += 1;")
        self.assertFalse(g[5].ok)                       # 用例没有报告任何运行证据

    def test_v6_accepts_evidence_recorded_before_the_final_compare(self):
        # trampoline_flood 的运行证据（次要缺页次数）在循环结束后、最终比较之前才记下，不在循环体里
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS])],
                      entry_kind="entry", expect_instr=None, evidence="page_faults", body="state->page[0];",
                      final_extra="state->page_faults = usage.ru_minflt;", evidence_written="page_faults")
        self.assertTrue(g[5].ok, g[5].detail)

    def test_v6_fails_when_evidence_is_nowhere_in_the_source(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS])],
                      entry_kind="entry", expect_instr=None, evidence="page_faults", body="state->page[0];",
                      evidence_written="page_faults")
        self.assertFalse(g[5].ok)                       # 源码里没有制造入口的代码，运行证据另有来源


class ResultParsingTest(unittest.TestCase):
    """框架的结果文件有两种写法：0102 上的版本每个用例一行，0104 上的版本每个字段占一行。
    0104 上曾因为只认单行写法，把运行通过的用例判成了 V3 失败。下面的多行片段取自 0104 的真实输出。"""

    BLOCK_PASS = ("tests:\n"
                  "- test: sdc_fuzzing_abc\n"
                  "  details: { quality: beta, description: \"sdc-fuzzing 自动生成\" }\n"
                  "  state: { seed: 'AES:e82aecee', iteration: 0, retry: false }\n"
                  "  time-at-start: { elapsed:      0.000, now: !!timestamp '2026-12-19T07:48:56Z' }\n"
                  "  result: pass\n"
                  "  time-at-end:   { elapsed:   2000.000, now: !!timestamp '2026-12-19T07:48:58Z' }\n"
                  "  test-runtime: 2001.253\n"
                  "- test: mce_check\n"
                  "  result: pass\n"
                  "exit: pass\n")
    BLOCK_FAIL = BLOCK_PASS.replace("  result: pass\n  time-at-end", "  result: fail\n  time-at-end")

    def test_block_style(self):
        self.assertEqual(verify._result_kind(self.BLOCK_PASS, "sdc_fuzzing_abc"), "pass")
        self.assertEqual(verify._result_kind(self.BLOCK_FAIL, "sdc_fuzzing_abc"), "fail")
        self.assertEqual(verify._result_kind(self.BLOCK_PASS, "sdc_fuzzing_nope"), None)

    def test_flow_style(self):
        self.assertEqual(verify._result_kind(YAML_PASS, "sdc_fuzzing_abc"), "pass")
        self.assertEqual(verify._result_kind(YAML_FAIL, "sdc_fuzzing_abc"), "fail")

    def test_other_test_result_does_not_leak(self):
        text = ("tests:\n- { test: mce_check, result: fail }\n- { test: sdc_fuzzing_abc, result: pass }\n"
                "- test: mce_check\n  result: fail\n")
        self.assertEqual(verify._result_kind(text, "sdc_fuzzing_abc"), "pass")

    def test_any_non_pass_occurrence_wins(self):
        # 同一次运行里用例出现多次（例如重试）：只要有一次没有通过，就不能算通过
        text = "tests:\n- { test: sdc_fuzzing_abc, result: pass }\n- { test: sdc_fuzzing_abc, result: fail }\n"
        self.assertEqual(verify._result_kind(text, "sdc_fuzzing_abc"), "fail")

    def test_all_gates_pass_with_block_style_output(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [self.BLOCK_PASS, self.BLOCK_PASS, self.BLOCK_FAIL, self.BLOCK_FAIL,
                               self.BLOCK_PASS, self.BLOCK_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertTrue(all(x.ok for x in g), [(x.gate, x.detail) for x in g])


class GatesTest(unittest.TestCase):
    def test_multi_thread_run_is_required_to_pass(self):
        # 框架在一个子进程里让多个工作线程共用同一份 test->data：只做单线程运行发现不了
        # 线程之间互相改写数据的问题，所以还要用多个线程再跑一次
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertFalse(g[2].ok)
        self.assertIn("多线程", g[2].detail)

    def test_all_pass(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertEqual([x.gate for x in g], ["V1", "V2", "V3", "V4", "V5", "V6", "V7"])
        self.assertTrue(all(x.ok for x in g), [(x.gate, x.detail) for x in g])

    def test_quiet_skip_fails_v3_and_dependents(self):
        yaml_skip = "tests:\n- { test: sdc_fuzzing_abc, result: skip }\nexit: pass\n"
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]), ("-o", [yaml_skip]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertFalse(g[2].ok)
        self.assertFalse(any(x.ok for x in g[3:]))

    def test_injection_must_go_red(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS] * 6),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertTrue(g[2].ok)
        self.assertFalse(g[3].ok)
        self.assertFalse(g[4].ok)

    def test_missing_pinned_instruction_fails_v6(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]), ("-d", ["ffff80008013ae40:\tnop\n"])])
        self.assertFalse(g[5].ok)
        self.assertIn("ldr", g[5].detail)

    def test_v6_accepts_objdump_output_with_raw_bytes(self):
        # objdump 默认在助记符前面打印机器码字节
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["   138:\tb9402260 \tldr\tw0, [x19]\n   13c:\tb9400000 \tadd\tx0, x0, x1\n"])],
                      instr_shapes=["ldr wr, [r]", "add r, r, r"])
        self.assertTrue(g[5].ok, g[5].detail)

    def test_v6_tells_32_bit_form_from_64_bit_form(self):
        # 内核里出错的是 32 位形式的 add w；用例里钉成了 64 位形式的 add x，不能算通过
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["   13c:\t8b010000 \tadd\tx0, x1, x2\n"])],
                      instr_shapes=["add wr, wr, wr"])
        self.assertFalse(g[5].ok)
        g = gates_for([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["   13c:\t0b010000 \tadd\tw0, w1, w2\n"])],
                      instr_shapes=["add wr, wr, wr"])
        self.assertTrue(g[5].ok, g[5].detail)

    def test_build_warning_in_generated_file_fails_v1(self):
        g = gates_for([("ninja", ["../tests/cpu/sdc_fuzzing/sdc_fuzzing_abc.cpp:9:3: warning: unused variable\n"])])
        self.assertFalse(g[0].ok)
        self.assertIn("unused variable", g[0].detail)

    def test_build_error_shows_the_compiler_message(self):
        # 编译失败时要报出编译器指出的那一行错误，不能只有 ninja 的最后一句
        output = ("[5/9] Compiling C++ object x.cpp.o\n"
                  "../tests/cpu/sdc_fuzzing/sdc_fuzzing_abc.cpp:142:40: error: too few arguments to function\n"
                  "ninja: build stopped: subcommand failed.\n")

        def run(argv, timeout=120, env=None):
            if argv[0] == "ninja":
                error = kernel.ToolError(f"ninja 执行失败: {output.strip().splitlines()[-1]}")
                error.output = output
                raise error
            return ""
        gates = verify.run_gates(pathlib.Path(tempfile.mkdtemp()),
                                 generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x"),
                                 run=run, check_user_time=False)
        self.assertFalse(gates[0].ok)
        self.assertIn("sdc_fuzzing_abc.cpp:142:40: error: too few arguments to function", gates[0].detail)

    def test_v4_runs_with_preload_and_size(self):
        run = FakeRun([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]), ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        repo = pathlib.Path(tempfile.mkdtemp())
        spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT, compare_bytes=4096)
        verify.run_gates(repo, spec, run=run, check_user_time=False)
        preloaded = [env for _, env in run.calls if env and "fe_shim.so" in env.get("LD_PRELOAD", "")]
        self.assertEqual(len(preloaded), 1)                    # 只有注错方法一那一次运行带预载
        self.assertEqual(preloaded[0].get("SDC_FUZZING_FLIP_SIZE"), "4096")
        self.assertTrue(any(argv[:2] == ["gcc", "-shared"] for argv, _ in run.calls))

    def test_inject_header_restored_after_gates(self):
        repo = pathlib.Path(tempfile.mkdtemp())
        run = FakeRun([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]), ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT, compare_bytes=4096)
        verify.run_gates(repo, spec, run=run, check_user_time=False)
        self.assertNotIn("define", (repo / generate.GEN_DIR / "sdc_fuzzing_inject.h").read_text())


class CpuTimeTest(unittest.TestCase):
    """“制造入口”型用例的工作量主要在内核态：核对的是用户态加内核态的耗时。"""

    def _gates(self, user, system):
        from unittest import mock
        times = [type("T", (), {"children_user": 0.0, "children_system": 0.0})()]
        clock = type("Clock", (), {"children_user": user, "children_system": system})()
        script = [("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                  ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]), ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])]
        with mock.patch.object(verify.os, "times", side_effect=lambda: times.pop(0) if times else clock):
            return gates_for(script, check_user_time=True)

    def test_kernel_time_counts(self):
        self.assertTrue(self._gates(0.1, 2.5)[2].ok)

    def test_too_little_cpu_time_fails(self):
        self.assertFalse(self._gates(0.2, 0.1)[2].ok)


class AbnormalExitTest(unittest.TestCase):
    def test_nonzero_exit_is_a_failed_gate_not_an_exception(self):
        def run(argv, timeout=120, env=None):
            if "-o" in argv:
                raise kernel.ToolError("builddir/sdcshield 执行失败: exit: invalid")
            return "sdc_fuzzing_abc\n" if "--list-tests" in argv else ""
        repo = pathlib.Path(tempfile.mkdtemp())
        spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT)
        gates = verify.run_gates(repo, spec, run=run, check_user_time=False)
        self.assertEqual(gates[0].gate, "V1")
        self.assertTrue(gates[0].ok)
        self.assertFalse(gates[2].ok)
        self.assertIn("exit: invalid", gates[2].detail)
        self.assertFalse(any(gate.ok for gate in gates[3:]))

    def test_fail_result_with_nonzero_exit_reads_the_result_file(self):
        # 用例报告出错时返回码非零：应当从结果文件里读到 fail，而不是崩溃
        def run(argv, timeout=120, env=None):
            if "-o" in argv:
                pathlib.Path(argv[argv.index("-o") + 1]).write_text(YAML_FAIL)
                raise kernel.ToolError("builddir/sdcshield 执行失败: exit: fail")
            return "sdc_fuzzing_abc\n" if "--list-tests" in argv else ""
        repo = pathlib.Path(tempfile.mkdtemp())
        spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT)
        gates = verify.run_gates(repo, spec, run=run, check_user_time=False)
        self.assertEqual(gates[2].detail, "结果文件里的结果是 fail")


class MultiThreadArgumentTest(unittest.TestCase):
    def test_second_and_last_runs_use_several_threads(self):
        run = FakeRun([("gcc", [""]), ("--list-tests", ["sdc_fuzzing_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS, YAML_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        repo = pathlib.Path(tempfile.mkdtemp())
        spec = generate.TestSpec(test_id="sdc_fuzzing_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT, expect_instr="ldr",
                                 instr_shapes=["ldr r, [r]"])
        obj = repo / "builddir/tests/cpu/sdc_fuzzing/libtests_sdc_fuzzing.a.p/sdc_fuzzing_abc.cpp.o"
        obj.parent.mkdir(parents=True)
        obj.write_bytes(b"")
        verify.run_gates(repo, spec, run=run, check_user_time=False)
        runs = [argv for argv, _ in run.calls if argv[0].endswith("sdcshield") and "-o" in argv]
        self.assertEqual(len(runs), 6)
        self.assertNotIn("16", runs[0])                    # 第一次：全部核
        self.assertIn("16", runs[1])                      # 第二次：16 个线程
        self.assertNotIn("16", runs[2])                   # 注错一、注错二：全部核
        self.assertNotIn("16", runs[3])
        self.assertNotIn("16", runs[4])                   # 还原检查：全部核
        self.assertIn("16", runs[5])                      # 还原检查：16 个线程


class ShimTest(unittest.TestCase):
    """预载的替换程序：真的编译出来，用一段小程序验证它只翻指定大小的比较。"""

    def test_shim_flips_only_matching_size(self):
        import os, subprocess, textwrap
        d = pathlib.Path(tempfile.mkdtemp())
        (d / "shim.c").write_text(verify.MEMCMP_SHIM_C, encoding="utf-8")
        (d / "main.c").write_text(textwrap.dedent("""
            #include <string.h>
            #include <stdio.h>
            int main() {
                char a[4096], b[4096];
                for (int i = 0; i < 4096; ++i) { a[i] = 0; b[i] = 0; }
                int small = memcmp(a, b, 16);
                int first = memcmp(a, b, 4096) != 0;
                int second = memcmp(a, b, 4096) != 0;    // 用例会比较两次，第二次也必须报不同
                printf("%d %d %d\\n", small, first, second);
                return 0;
            }
        """), encoding="utf-8")
        subprocess.run(["gcc", "-shared", "-fPIC", "-o", str(d / "fe_shim.so"), str(d / "shim.c")], check=True)
        subprocess.run(["gcc", "-o", str(d / "prog"), str(d / "main.c")], check=True)
        base_env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        plain = subprocess.run([str(d / "prog")], capture_output=True, text=True, env=base_env).stdout
        loaded = subprocess.run([str(d / "prog")], capture_output=True, text=True,
                                env={**base_env, "LD_PRELOAD": str(d / "fe_shim.so"),
                                     "SDC_FUZZING_FLIP_SIZE": "4096"}).stdout
        self.assertEqual(plain.strip(), "0 0 0")
        self.assertEqual(loaded.strip(), "0 1 1")


if __name__ == "__main__":
    unittest.main()
