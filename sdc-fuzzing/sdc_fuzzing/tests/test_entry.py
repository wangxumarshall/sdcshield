import pathlib
import tempfile
import unittest

from sdc_fuzzing import analyze, entry, pressure, records

FX = pathlib.Path(__file__).parent / "fixtures"


def survivable():
    return analyze.analyze_record(
        records.parse((FX / "spurious_block.txt").read_text(), pathlib.Path("d"))[0], None)


# 取工程编译参数时参照的源文件，按顺序找第一个在构建里的。
# 第一个只在 feat/migrate-opendcdiag-tests 分支上有；第二个在 main 上也有。
REFERENCE_SOURCES = ("supplement/spinlock_same_core_real.cpp", "misc/loop_check_m.cpp")


def reference_compile_command(compile_commands: str):
    """在 compile_commands.json 的内容里找参照源文件的编译命令，返回 (参数列表, 工作目录, 源文件路径)。
    参照文件都不在构建里时返回 None。"""
    import json, shlex
    entries = json.loads(compile_commands)
    for suffix in REFERENCE_SOURCES:
        for item in entries:
            if item["file"].endswith(suffix):
                return shlex.split(item["command"]), item["directory"], item["file"]
    return None


def syntax_errors(spec):
    """用工程的编译参数对渲染出的用例做一次语法检查，返回编译器的报错和警告（通过时为空字符串）。
    没有构建参数表或找不到参照的编译命令时返回 None。"""
    import subprocess
    from sdc_fuzzing import generate
    compile_commands = pathlib.Path("builddir/compile_commands.json")
    if not compile_commands.exists():
        return None
    found = reference_compile_command(compile_commands.read_text())
    if found is None:
        return None
    args, directory, reference = found
    source = pathlib.Path(tempfile.mkdtemp()) / f"{spec.test_id}.cpp"
    (source.parent / "sdc_fuzzing_inject.h").write_text("/* off */\n")
    source.write_text(generate.render(spec), encoding="utf-8")
    kept, skip = [], False
    for arg in args:
        if skip:
            skip = False
            continue
        if arg == "-o":
            skip = True
            continue
        if arg == reference:
            continue
        kept.append(arg)
    proc = subprocess.run(kept + [f"-DTEST_ID_{spec.test_id}=1", "-fsyntax-only", str(source)],
                          capture_output=True, text=True, cwd=directory)
    return proc.stderr if proc.returncode == 0 else f"{proc.stderr}\n编译器返回 {proc.returncode}"


class EntrySpecTest(unittest.TestCase):
    def test_procfs_read(self):
        s = entry.spec_from_trigger(survivable(), pressure.PressureConfig())
        self.assertEqual(s.entry_kind, "entry")
        self.assertIn('open("/proc/interrupts"', s.body)
        self.assertIn("read(", s.body)
        self.assertIn("state->bytes_read", s.body)
        self.assertEqual(s.expect_instr, None)
        self.assertIn("memcmp(", s.check)
        self.assertIn("memcmp_or_fail(", s.check)
        self.assertEqual(s.origin["压力模块"], "P3 比较间隔 20.0 秒")
        self.assertEqual(s.loop_granularity, 1)          # 读一次文件要毫秒级，每次都看时间
        self.assertNotIn("asm volatile", s.body)        # 制造入口型用例不钉指令

    def test_futex_pingpong(self):
        a = survivable()
        a.trigger = ("futex_pingpong", "")
        s = entry.spec_from_trigger(a, pressure.PressureConfig())
        self.assertIn("syscall(SYS_futex", s.body)
        self.assertIn("FUTEX_WAIT", s.body)
        self.assertIn("FUTEX_WAKE", s.body)
        self.assertIn("state->ctx_switches", s.body)

    def test_none_without_trigger(self):
        a = survivable()
        a.trigger = None
        self.assertIsNone(entry.spec_from_trigger(a, pressure.PressureConfig()))

    def test_description_and_braces_in_rendered_entry_tests(self):
        # 制造入口型用例只接入 P3：描述里不能写 P1/P2，也不能说自己是“嫌疑指令序列的钉住版本”
        from sdc_fuzzing import generate
        for trigger in (("procfs_read", "/proc/interrupts"), ("futex_pingpong", ""), ("trampoline_flood", "")):
            a = survivable()
            a.trigger = trigger
            text = generate.render(entry.spec_from_trigger(a, pressure.PressureConfig()))
            line = next(item for item in text.splitlines() if "压力模块（ARM64）" in item)
            self.assertIn("制造入口", line, trigger)
            self.assertIn("带 P3 压力模块", line, trigger)
            self.assertNotIn("P1", line, trigger)
            self.assertNotIn("{{", text, trigger)

    def test_trampoline_flood_fallback(self):
        # 调用栈里没有系统调用帧：沿用 0203 的做法，在用户态制造缺页，让内核反复走进缺页异常处理路径
        a = survivable()
        a.trigger = ("trampoline_flood", "")
        s = entry.spec_from_trigger(a, pressure.PressureConfig())
        self.assertIn("mprotect(", s.body)
        self.assertIn("MADV_DONTNEED", s.body)
        self.assertIn("ru_minflt", s.final_extra)          # 运行证据取自本线程的次要缺页次数
        self.assertNotIn("SIGSEGV", s.body)                 # 不靠信号：读不可读的页面会让进程真的崩溃
        self.assertEqual(s.evidence, "page_faults")


class ReferenceCompileCommandTest(unittest.TestCase):
    """两项“用工程参数真实编译”的测试，靠构建参数表里一个参照源文件的编译命令取参数。
    参照文件要按顺序找第一个在构建里的：原来的唯一参照只在 feat/migrate-opendcdiag-tests 分支上有，
    在 main 上找不到时，其中一项测试因变量没有赋值而报错。"""

    @staticmethod
    def _compile_commands(*files):
        import json
        return json.dumps([{"file": f"/repo/tests/cpu/{name}", "command": f"c++ -D{tag} ../tests/cpu/{name}",
                            "directory": "/repo/builddir"} for tag, name in files])

    def test_prefers_the_first_reference_in_order(self):
        text = self._compile_commands(("later", "misc/loop_check_m.cpp"),
                                      ("earlier", "supplement/spinlock_same_core_real.cpp"))
        self.assertEqual(reference_compile_command(text)[0][:2], ["c++", "-Dearlier"])

    def test_falls_back_to_a_reference_built_on_main(self):
        # main 上没有 supplement/ 目录：改用排在后面的参照
        text = self._compile_commands(("other", "misc/other.cpp"), ("fallback", "misc/loop_check_m.cpp"))
        self.assertEqual(reference_compile_command(text),
                         (["c++", "-Dfallback", "../tests/cpu/misc/loop_check_m.cpp"], "/repo/builddir",
                          "/repo/tests/cpu/misc/loop_check_m.cpp"))

    def test_none_when_no_reference_is_built(self):
        self.assertIsNone(reference_compile_command(self._compile_commands(("sve", "sve/other.cpp"))))


class RenderTrampolineTest(unittest.TestCase):
    def test_rendered_trampoline_test_compiles_with_the_project_flags(self):
        a = survivable()
        a.trigger = ("trampoline_flood", "")
        errors = syntax_errors(entry.spec_from_trigger(a, pressure.PressureConfig()))
        if errors is None:
            self.skipTest("没有 builddir/compile_commands.json，或找不到参照的编译命令")
        self.assertEqual(errors.strip(), "", errors[-1500:])

    def test_evidence_names(self):
        self.assertEqual(entry.EVIDENCE["procfs_read"], "bytes_read")
        self.assertEqual(entry.EVIDENCE["futex_pingpong"], "ctx_switches")


class RenderFutexTest(unittest.TestCase):
    """futex 触发方式：两个线程靠 futex 等待和唤醒。线程之间共享的状态必须声明成原子类型，
    生成的代码才能编译（0104 的真实数据里没有出现过这种触发方式，所以此前没有任何测试编译过它）。"""

    def test_rendered_futex_test_compiles_with_the_project_flags(self):
        a = survivable()
        a.trigger = ("futex_pingpong", "")
        errors = syntax_errors(entry.spec_from_trigger(a, pressure.PressureConfig()))
        if errors is None:
            self.skipTest("没有 builddir/compile_commands.json，或找不到参照的编译命令")
        self.assertEqual(errors.strip(), "", errors[-1500:])


    def test_helper_wait_has_a_timeout_so_shutdown_cannot_hang(self):
        # 工作线程结束的那一刻，助手线程可能刚检查过停止标志、还没进入等待，清理时发出的唤醒会落空，
        # 助手线程就会一直等下去。等待带上超时，它最多再等一小段时间就重新检查停止标志
        self.assertIn("const timespec fe_wait", entry.FUTEX_INIT)
        self.assertIn("FUTEX_WAIT_PRIVATE, 0, &fe_wait", entry.FUTEX_INIT)


class RenderEntryTest(unittest.TestCase):
    def test_rendered_entry_test_compiles_with_the_project_flags(self):
        from sdc_fuzzing import generate
        spec = entry.spec_from_trigger(survivable(), pressure.PressureConfig())
        text = generate.render(spec)
        # 缓冲区和计数都是每个工作线程一份的，跨线程只汇总证据计数：
        # 框架在一个子进程里只调用一次初始化函数，多个工作线程共用同一个 test->data
        self.assertIn("FeThread *state = fe_thread_new();", text)
        self.assertIn("shared->evidence.fetch_add(state->bytes_read", text)
        self.assertIn("shared->evidence.load()", text)
        self.assertIn("sdc-fuzzing evidence: bytes_read=%llu", text)
        errors = syntax_errors(spec)
        if errors is None:
            self.skipTest("没有 builddir/compile_commands.json，或找不到参照的编译命令")
        self.assertEqual(errors.strip(), "", errors[-1500:])


if __name__ == "__main__":
    unittest.main()
