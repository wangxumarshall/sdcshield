#!/usr/bin/env python3
"""验证门 V1 到 V7：编译、注册、单线程短跑、两种注错、反汇编核对、还原。

注错验证是内置的，不需要另备软件：
  注错方法一  预载一个极小的替换程序，运行时接管比较函数，比较时故意翻一位
  注错方法二  生成的用例自带编译期开关 SDC_FUZZING_INJECT，打开后故意弄错一个值
沿用的是 0102 上一直使用的两种做法。
"""
from __future__ import annotations

import dataclasses
import glob
import inspect
import os
import pathlib
import re
import tempfile

from . import generate, kernel, lift

# 预载的替换程序：当比较的字节数等于环境变量 SDC_FUZZING_FLIP_SIZE 时，先把第二个缓冲区
# 的最后一个字节异或 1，再比较。比较由本程序自己完成，不借用系统库，避免预载时的递归问题。
MEMCMP_SHIM_C = r"""#include <stdlib.h>

int memcmp(const void *a, const void *b, unsigned long n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    const char *size_text = getenv("SDC_FUZZING_FLIP_SIZE");
    unsigned long wanted = 0;
    if (size_text) {
        while (*size_text >= '0' && *size_text <= '9')
            wanted = wanted * 10 + (unsigned long)(*size_text++ - '0');
    }
    if (wanted != 0 && wanted == n)
        /* 把第二个缓冲区的最后一个字节设成与第一个不同。写成赋值而不是异或：
           用例会比较两次（发现不同后由框架再比较一次报告细节），重复调用不能把数据复原 */
        ((unsigned char *)b)[n - 1] = (unsigned char)(x[n - 1] ^ 1);
    for (unsigned long i = 0; i < n; ++i)
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    return 0;
}
"""

_OBJDUMP_RE = re.compile(r"^\s*([0-9a-f]+):\s+(.*?)\s*$")
# 机器码固定打印成 8 位十六进制；助记符（如 add）本身也可能是十六进制字符，所以按长度区分
_HEX_TOKEN_RE = re.compile(r"^[0-9a-f]{8}(-[0-9a-f]{8})?$")


def shapes_in(disassembly: str) -> set:
    """反汇编文本里出现过的指令形状（助记符加操作数，寄存器编号统一写成 r）。"""
    return set(shape_sequence(disassembly))


def shape_sequence(disassembly: str) -> list:
    """反汇编文本里每条指令的形状，按出现顺序排列，重复的保留。"""
    found = []
    for line in disassembly.splitlines():
        match = _OBJDUMP_RE.match(line)
        if not match:
            continue
        tokens = match.group(2).split()
        while tokens and _HEX_TOKEN_RE.match(tokens[0]):
            tokens.pop(0)                     # objdump 默认在助记符前打印机器码字节
        if not tokens:
            continue
        operands = " ".join(tokens[1:]).split("//")[0].strip()
        found.append(f"{tokens[0]} {lift._REGISTER_RE.sub(lift.register_shape, operands)}".rstrip())
    return found


def missing_in_order(sequence, expected) -> list:
    """钉住的指令必须按原顺序出现在反汇编里，每一条都要有（中间隔着别的指令不要紧）。
    只核对“出现过”不够：同一种形状可能出现多次，一条不能顶两条，顺序颠倒也不能算数。
    返回按顺序找不到的那些。"""
    remaining = iter(sequence)
    return [shape for shape in expected if not any(item == shape for item in remaining)]


_EVIDENCE_RE = r"sdc-fuzzing evidence: {name}=([1-9][0-9]*)"


@dataclasses.dataclass
class GateResult:
    """一道验证的结果。detail 写明通过或失败的依据。"""

    gate: str
    ok: bool
    detail: str


def _accepts_env(run) -> bool:
    try:
        return "env" in inspect.signature(run).parameters
    except (TypeError, ValueError):
        return False


def _run(run, argv, env=None, timeout=600):
    if env is not None and _accepts_env(run):
        return run(argv, timeout=timeout, env=env)
    return run(argv, timeout=timeout)


def _result_kind(text: str, test_id: str):
    """结果文件里这个用例的结果。框架的结果文件有两种写法，都要认：
    单行 `- { test: 名字, result: pass }`，多行 `- test: 名字` 之后每行一个字段（其中有 `result: pass`）。
    同一次运行里用例可能出现多次（例如重试），只要有一次没有通过，就返回那一次的结果。"""
    results = []
    current = None
    for raw in text.splitlines():
        line = raw.strip()
        match = re.match(r"-\s*\{(.*)\}\s*$", line)
        if match:
            name = re.search(r"\btest:\s*([A-Za-z0-9_]+)", match.group(1))
            result = re.search(r"(?:^|,)\s*result:\s*(\w+)", match.group(1))
            if name and result and name.group(1) == test_id:
                results.append(result.group(1))
            current = None
            continue
        match = re.match(r"-\s*test:\s*([A-Za-z0-9_]+)\s*$", line)
        if match:
            current = match.group(1)
            continue
        match = re.match(r"result:\s*(\w+)\s*$", line)
        if match and current == test_id:
            results.append(match.group(1))
    return next((kind for kind in results if kind != "pass"), results[0] if results else None)


def _sdcshield_argv(repo: pathlib.Path, spec: generate.TestSpec, duration_ms: int, out: pathlib.Path,
                  threads: int = 1) -> list:
    """threads 为 0 表示用全部核；否则用这么多个线程。"""
    argv = [str(repo / "builddir" / "sdcshield"), "--quality=-1", "-e", spec.test_id,
            "-t", str(duration_ms)]
    if threads:
        argv += ["-n", str(threads)]
    return argv + ["-Y", "-o", str(out)]


MULTI_THREADS = 16


def _build(run, repo: pathlib.Path):
    try:
        output = _run(run, ["ninja", "-C", str(repo / "builddir"), "-j", kernel.build_jobs()], timeout=7200)
    except kernel.ToolError as exc:
        message = str(exc)
        # ToolError 只带最后一行输出；编译错误在前面几行，这里重新取回编译器的错误行
        errors = [line.strip() for line in getattr(exc, "output", "").splitlines()
                  if "error:" in line and "tests/cpu/sdc_fuzzing/" in line]
        detail = "；".join(dict.fromkeys(errors[:5])) or message
        return False, f"编译失败：{detail}"
    warnings = [line.strip() for line in output.splitlines()
                if "warning:" in line and "tests/cpu/sdc_fuzzing/" in line]
    if warnings:
        return False, "生成的文件有编译警告：" + "；".join(warnings[:5])
    return True, "编译通过，生成的文件没有警告"


def run_gates(repo, spec: generate.TestSpec, duration_ms: int = 2000, run=kernel.run_cmd,
              check_user_time: bool = True, evidence: str | None = None) -> list:
    """依次执行 V1 到 V7。任何一步失败，后面依赖它的步骤直接记为失败并写明原因。"""
    repo = pathlib.Path(repo)
    results = []

    def record(gate: str, ok: bool, detail: str) -> bool:
        results.append(GateResult(gate, ok, detail))
        return ok

    def skipped(gate: str) -> bool:
        return record(gate, False, f"前一步没有通过，{gate} 未执行")

    if not record("V1", *_build(run, repo)):
        for gate in ("V2", "V3", "V4", "V5", "V6", "V7"):
            skipped(gate)
        return results
    try:
        listing = _run(run, [str(repo / "builddir" / "sdcshield"), "--quality=-1", "--list-tests"])
        if not record("V2", spec.test_id in listing.split(),
                      f"用例 {spec.test_id} 已注册" if spec.test_id in listing.split()
                      else f"用例 {spec.test_id} 不在 --list-tests 的输出里"):
            for gate in ("V3", "V4", "V5", "V6", "V7"):
                skipped(gate)
            return results

        def short_run(env=None, threads=1):
            out = pathlib.Path(tempfile.mkdtemp(prefix="sdc_fuzzing-gate-")) / "out.yaml"
            # “制造入口”型用例把运行证据写进这个文件（测试进程的标准输出会被框架丢弃）
            evidence_file = out.parent / "evidence.txt"
            env = dict(env or os.environ)
            env["SDC_FUZZING_EVIDENCE_FILE"] = str(evidence_file)
            before = os.times()
            text = ""
            try:
                text = _run(run, _sdcshield_argv(repo, spec, duration_ms, out, threads), env=env,
                            timeout=max(600, duration_ms // 1000 * 6 + 120))
            except kernel.ToolError as exc:
                # 用例报告出错、超时或异常退出时进程返回码非零：这是一道验证没通过，不是程序故障
                if not out.exists():
                    return None, 0.0, str(exc)
            after = os.times()
            if evidence_file.exists():
                text = (text or "") + "\n" + evidence_file.read_text(encoding="utf-8", errors="replace")
            # 用户态加内核态：读内核文件、futex 等待唤醒这类用例的工作量主要在内核态
            cpu = (after.children_user - before.children_user) + (after.children_system - before.children_system)
            if out.exists():
                text = out.read_text(encoding="utf-8", errors="replace") + "\n" + (text or "")
            return _result_kind(text, spec.test_id), cpu, text

        kind, cpu, run_text = short_run()
        multi_ok, multi_detail = True, ""
        if kind == "pass":
            # 再用多个线程跑一次：框架在一个子进程里让多个工作线程共用同一份 test->data，
            # 只做单线程运行发现不了线程之间互相改写数据的问题
            multi_kind, _, multi_text = short_run(threads=MULTI_THREADS)
            multi_ok = multi_kind == "pass"
            multi_detail = ("" if multi_ok else
                            f"；多线程（{MULTI_THREADS} 个线程）运行的结果是 {multi_kind}"
                            if multi_kind else f"；多线程（{MULTI_THREADS} 个线程）运行没有正常结束：{multi_text}")
        if kind == "pass" and check_user_time and cpu < duration_ms / 2000:
            record("V3", False, f"用例通过但处理器耗时只有 {cpu:.2f} 秒，疑似没有真正运行")
            kind = None
        else:
            record("V3", kind == "pass" and multi_ok,
                   "单线程和多线程运行都通过" if kind == "pass" and multi_ok
                   else (f"结果文件里的结果是 {kind}" if kind else (run_text or "没有结果文件")) + multi_detail)
        if kind != "pass":
            for gate in ("V4", "V5", "V6", "V7"):
                skipped(gate)
            return results

        # 注错方法一：预载替换程序
        try:
            shim_dir = pathlib.Path(tempfile.mkdtemp(prefix="sdc_fuzzing-shim-"))
            (shim_dir / "fe_shim.c").write_text(MEMCMP_SHIM_C, encoding="utf-8")
            _run(run, ["gcc", "-shared", "-fPIC", "-o", str(shim_dir / "fe_shim.so"),
                       str(shim_dir / "fe_shim.c")])
            env = dict(os.environ)
            env["LD_PRELOAD"] = str(shim_dir / "fe_shim.so")
            env["SDC_FUZZING_FLIP_SIZE"] = str(spec.compare_bytes)
            injected, _, _ = short_run(env)
            record("V4", injected == "fail",
                   "注错后用例报告了出错" if injected == "fail"
                   else f"注错后用例的结果是 {injected}，没有报错")
        except kernel.ToolError as exc:
            record("V4", False, f"注错方法一无法执行：{exc}")
        if not results[-1].ok:
            for gate in ("V5", "V6", "V7"):
                skipped(gate)
            return results

        # 注错方法二：编译期开关
        try:
            generate.write_inject_header(repo, True)
            built, detail = _build(run, repo)
            injected, _, _ = short_run() if built else (None, 0.0, "")
            record("V5", built and injected == "fail",
                   "注错后用例报告了出错" if injected == "fail"
                   else (f"注错后用例的结果是 {injected}，没有报错" if built else detail))
        except kernel.ToolError as exc:
            record("V5", False, f"注错方法二无法执行：{exc}")
        if not results[-1].ok:
            for gate in ("V6", "V7"):
                skipped(gate)
            return results

        # 反汇编核对，或“制造入口”型用例的替代检查
        if evidence is not None:
            # 运行证据可能在循环体里累计，也可能在循环结束后、最终比较之前才记下（trampoline_flood）
            has_state = any(f"state->{evidence}" in part for part in (spec.body, spec.final_extra))
            match = re.search(_EVIDENCE_RE.format(name=re.escape(evidence)), run_text)
            record("V6", has_state and match is not None,
                   "源码里有制造入口的代码，运行时该路径确实被执行"
                   if has_state and match else
                   "源码里缺少制造入口的代码，或运行时没有执行到该路径")
        elif spec.expect_instr:
            objects = glob.glob(str(repo / "builddir" / "**" / f"{spec.test_id}.cpp.o"), recursive=True)
            if not objects:
                record("V6", False, "找不到用例的目标文件，无法核对指令")
            elif not spec.instr_shapes:
                record("V6", False, "没有给出要核对的指令形状，无法确认钉住的指令序列还在")
            else:
                # 逐条核对钉住的指令形状（助记符加操作数）：只看助记符的话，
                # 把序列换成普通 C++ 后文件里别的同类指令也能让它通过
                found = shape_sequence(_run(run, ["objdump", "-d", objects[0]]))
                missing = missing_in_order(found, spec.instr_shapes)
                record("V6", not missing,
                       f"反汇编里按顺序有全部 {len(spec.instr_shapes)} 条钉住的指令"
                       if not missing else "反汇编里没有按顺序找到这些钉住的指令：" + "；".join(missing))
        else:
            record("V6", False, "既没有要核对的指令，也没有运行证据的要求")
        if not results[-1].ok:
            skipped("V7")
            return results

        # 还原
        generate.write_inject_header(repo, False)
        built, detail = _build(run, repo)
        restored, _, _ = short_run() if built else (None, 0.0, "")
        restored_multi, _, _ = short_run(threads=MULTI_THREADS) if built and restored == "pass" else (None, 0.0, "")
        record("V7", built and restored == "pass" and restored_multi == "pass",
               "还原后重新编译，单线程和多线程运行都通过" if restored == "pass" and restored_multi == "pass"
               else (f"还原后的结果是 {restored}" if built else detail))
        return results
    finally:
        generate.write_inject_header(repo, False)
