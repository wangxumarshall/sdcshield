import pathlib
import tempfile
import unittest

from scripts.find_error import generate, verify

YAML_PASS = "tests:\n- { test: find_error_abc, result: pass }\nexit: pass\n"
YAML_FAIL = "tests:\n- { test: find_error_abc, result: fail }\nexit: fail\n"


class FakeRun:
    """按命令返回预制输出。关键词按先后顺序匹配，同一个关键词的多次输出按调用顺序逐个取用。
    calls 记录每次调用的 (argv, env)。"""

    def __init__(self, script):
        self.script = [(key, list(outputs)) for key, outputs in script]
        self.calls = []

    def __call__(self, argv, timeout=120, env=None):
        self.calls.append((argv, env))
        for key, outputs in self.script:
            if key in argv:
                return outputs.pop(0) if outputs else ""
        return ""


def gates_for(script, **kwargs):
    repo = pathlib.Path(tempfile.mkdtemp())
    obj = repo / "builddir/tests/cpu/find_error/libtests_find_error.a.p/find_error_abc.cpp.o"
    obj.parent.mkdir(parents=True)
    obj.write_bytes(b"")
    spec = generate.TestSpec(test_id="find_error_abc", title="t", origin={}, body="x",
                             check=generate.CHECK_STATEMENT, compare_bytes=4096,
                             entry_kind=kwargs.pop("entry_kind", "pinned"),
                             expect_instr=kwargs.pop("expect_instr", "ldr"))
    return verify.run_gates(repo, spec, run=FakeRun(script), check_user_time=False, **kwargs)


class GatesTest(unittest.TestCase):
    def test_all_pass(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]),
                       ("-o", [YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertEqual([x.gate for x in g], ["V1", "V2", "V3", "V4", "V5", "V6", "V7"])
        self.assertTrue(all(x.ok for x in g), [(x.gate, x.detail) for x in g])

    def test_quiet_skip_fails_v3_and_dependents(self):
        yaml_skip = "tests:\n- { test: find_error_abc, result: skip }\nexit: pass\n"
        g = gates_for([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]), ("-o", [yaml_skip]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertFalse(g[2].ok)
        self.assertFalse(any(x.ok for x in g[3:]))

    def test_injection_must_go_red(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]),
                       ("-o", [YAML_PASS, YAML_PASS, YAML_PASS, YAML_PASS]),
                       ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        self.assertTrue(g[2].ok)
        self.assertFalse(g[3].ok)
        self.assertFalse(g[4].ok)

    def test_missing_pinned_instruction_fails_v6(self):
        g = gates_for([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]),
                       ("-o", [YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS]), ("-d", ["ffff80008013ae40:\tnop\n"])])
        self.assertFalse(g[5].ok)
        self.assertIn("ldr", g[5].detail)

    def test_build_warning_in_generated_file_fails_v1(self):
        g = gates_for([("ninja", ["../tests/cpu/find_error/find_error_abc.cpp:9:3: warning: unused variable\n"])])
        self.assertFalse(g[0].ok)
        self.assertIn("unused variable", g[0].detail)

    def test_v4_runs_with_preload_and_size(self):
        run = FakeRun([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]),
                       ("-o", [YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS]), ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        repo = pathlib.Path(tempfile.mkdtemp())
        spec = generate.TestSpec(test_id="find_error_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT, compare_bytes=4096)
        verify.run_gates(repo, spec, run=run, check_user_time=False)
        preloaded = [env for _, env in run.calls if env and "fe_shim.so" in env.get("LD_PRELOAD", "")]
        self.assertEqual(len(preloaded), 1)                    # 只有注错方法一那一次运行带预载
        self.assertEqual(preloaded[0].get("FIND_ERROR_FLIP_SIZE"), "4096")
        self.assertTrue(any(argv[:2] == ["gcc", "-shared"] for argv, _ in run.calls))

    def test_inject_header_restored_after_gates(self):
        repo = pathlib.Path(tempfile.mkdtemp())
        run = FakeRun([("gcc", [""]), ("--list-tests", ["find_error_abc\n"]),
                       ("-o", [YAML_PASS, YAML_FAIL, YAML_FAIL, YAML_PASS]), ("-d", ["ffff80008013ae3c:\tldr\tx0, [x1]\n"])])
        spec = generate.TestSpec(test_id="find_error_abc", title="t", origin={}, body="x",
                                 check=generate.CHECK_STATEMENT, compare_bytes=4096)
        verify.run_gates(repo, spec, run=run, check_user_time=False)
        self.assertNotIn("define", (repo / generate.GEN_DIR / "find_error_inject.h").read_text())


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
                int big = memcmp(a, b, 4096) != 0;
                printf("%d %d\\n", small, big);
                return 0;
            }
        """), encoding="utf-8")
        subprocess.run(["gcc", "-shared", "-fPIC", "-o", str(d / "fe_shim.so"), str(d / "shim.c")], check=True)
        subprocess.run(["gcc", "-o", str(d / "prog"), str(d / "main.c")], check=True)
        base_env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        plain = subprocess.run([str(d / "prog")], capture_output=True, text=True, env=base_env).stdout
        loaded = subprocess.run([str(d / "prog")], capture_output=True, text=True,
                                env={**base_env, "LD_PRELOAD": str(d / "fe_shim.so"),
                                     "FIND_ERROR_FLIP_SIZE": "4096"}).stdout
        self.assertEqual(plain.strip(), "0 0")
        self.assertEqual(loaded.strip(), "0 1")


if __name__ == "__main__":
    unittest.main()
