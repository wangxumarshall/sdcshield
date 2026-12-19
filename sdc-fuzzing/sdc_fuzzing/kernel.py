#!/usr/bin/env python3
"""内核镜像：vmlinux 的符号表与反汇编窗口。"""
from __future__ import annotations

import bisect
import dataclasses
import os
import pathlib
import re
import subprocess

from .logfiles import FindErrorError

_NM_RE = re.compile(r"^([0-9a-f]+)\s+(?:([0-9a-f]+)\s+)?([a-zA-Z])\s+(\S+)$")
_OBJDUMP_LINE_RE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
_FRAME_OFF_RE = re.compile(r"^(.+?)\+0x([0-9a-f]+)(?:/0x([0-9a-f]+))?$")
_BANNER_RE = re.compile(r"Linux version (\S+)")


class ToolError(FindErrorError):
    """外部工具缺失或执行失败。"""


def run_cmd(argv, timeout: int = 120, env=None, cwd=None) -> str:
    """运行外部命令并返回标准输出；工具缺失、超时、返回码非零都抛 ToolError。
    env 为 None 时继承当前环境；cwd 为 None 时在当前目录运行。"""
    argv = [str(item) for item in argv]
    try:
        # 不用 text=True：readelf 等工具的输出里可能混有非 UTF-8 字节，必须容错解码
        proc = subprocess.run(argv, capture_output=True, timeout=timeout, env=env, cwd=cwd)
    except FileNotFoundError:
        raise ToolError(f"缺少工具 {argv[0]}") from None
    except subprocess.TimeoutExpired:
        raise ToolError(f"{argv[0]} 超时（{timeout} 秒）") from None
    stdout = proc.stdout.decode("utf-8", errors="replace")
    if proc.returncode != 0:
        stderr = proc.stderr.decode("utf-8", errors="replace")
        lines = (stderr or stdout).strip().splitlines()
        error = ToolError(f"{argv[0]} 执行失败: {lines[-1] if lines else proc.returncode}")
        error.output = stdout + "\n" + stderr       # 完整输出留给调用方取用
        raise error
    return stdout


def find_vmlinux(release, root=pathlib.Path("/")):
    """按内核版本找 vmlinux；找不到或候选不唯一时返回 None。root 只用于测试。"""
    root = pathlib.Path(root)
    if release:
        candidates = (
            root / "usr/lib/debug/lib/modules" / release / "vmlinux",
            root / "usr/lib/debug/usr/lib/modules" / release / "vmlinux",
            root / "boot" / f"vmlinux-{release}",
        )
        for candidate in candidates:
            if candidate.is_file():
                return candidate
        return None
    found = sorted((root / "usr/lib/debug/lib/modules").glob("*/vmlinux"))
    return found[0] if len(found) == 1 else None


@dataclasses.dataclass
class Instr:
    """一条反汇编出来的指令。raw 是带地址的整行文本。"""

    addr: int
    mnemonic: str
    operands: str
    raw: str


@dataclasses.dataclass
class Symbol:
    addr: int
    size: int
    name: str


class KernelImage:
    """一个 vmlinux：符号表只加载一次，反汇编按需调用 objdump。"""

    def __init__(self, vmlinux, run=run_cmd):
        self.vmlinux = pathlib.Path(vmlinux)
        self.run = run
        self._symbols = []
        self._by_name = {}          # 名字 -> 符号列表（内核里有很多同名函数）
        self._addrs = []
        self._loaded = False

    def _load(self):
        if self._loaded:
            return
        out = self.run(["nm", "-S", "-n", "--defined-only", str(self.vmlinux)])
        for line in out.splitlines():
            match = _NM_RE.match(line)
            if not match or match.group(3) not in ("t", "T"):
                continue
            symbol = Symbol(int(match.group(1), 16),
                            int(match.group(2), 16) if match.group(2) else 0,
                            match.group(4))
            self._symbols.append(symbol)
            self._by_name.setdefault(symbol.name, []).append(symbol)
        self._symbols.sort(key=lambda item: item.addr)
        self._addrs = [item.addr for item in self._symbols]
        self._loaded = True

    def symbol(self, name: str, size: int | None = None) -> Symbol:
        """按名字取符号；同名的不止一个时，用函数长度挑出正确的那一个。找不到时抛 KeyError。"""
        self._load()
        candidates = self._by_name.get(name)
        if not candidates:
            raise KeyError(name)
        if size is not None:
            same_size = [item for item in candidates if item.size == size]
            if same_size:
                return same_size[0]
        return candidates[0]

    def resolve(self, frame: str) -> int:
        """把“名字+0x偏移/0x长度”这样的栈帧换算成地址。"""
        match = _FRAME_OFF_RE.match(frame)
        if match:
            size = int(match.group(3), 16) if match.group(3) else None
            return self.symbol(match.group(1), size).addr + int(match.group(2), 16)
        return self.symbol(frame).addr

    def function_range(self, addr: int):
        """返回包含 addr 的函数的 (起始地址, 结束地址)；找不到时抛 KeyError。"""
        self._load()
        index = bisect.bisect_right(self._addrs, addr) - 1
        if index < 0:
            raise KeyError(f"地址 {addr:#x} 不在任何符号之前")
        symbol = self._symbols[index]
        if symbol.size:
            end = symbol.addr + symbol.size
        elif index + 1 < len(self._symbols):
            end = self._symbols[index + 1].addr
        else:
            end = addr + 4
        if not (symbol.addr <= addr < end):
            raise KeyError(f"地址 {addr:#x} 不在符号 {symbol.name} 的范围内")
        return symbol.addr, end

    def disassemble(self, start: int, end: int) -> list:
        """反汇编 [start, end) 地址范围，返回其中的指令。"""
        out = self.run(["objdump", "-d", "--no-show-raw-insn",
                        f"--start-address={start:#x}", f"--stop-address={end:#x}",
                        str(self.vmlinux)])
        instructions = []
        for line in out.splitlines():
            match = _OBJDUMP_LINE_RE.match(line)
            if not match:
                continue
            addr = int(match.group(1), 16)
            if start <= addr < end:
                instructions.append(Instr(addr, match.group(2), match.group(3).strip(), line.strip()))
        return instructions

    def release(self):
        """vmlinux 对应的内核版本（取自内核版本字符串）；取不到时返回 None。"""
        out = self.run(["readelf", "-p", ".rodata", str(self.vmlinux)])
        match = _BANNER_RE.search(out)
        return match.group(1) if match else None


def build_jobs() -> str:
    """构建并行度，与仓库的 scripts/build.sh 一致：环境变量 SDC_BUILD_JOBS 优先，否则取处理器数的一半（至少 1）。
    ninja 默认的并行度是处理器数加 2，全速并行会打满共享服务器的内存和处理器。"""
    text = os.environ.get("SDC_BUILD_JOBS", "")
    if text.isdigit() and int(text) >= 1:
        return text
    return str(max(1, (os.cpu_count() or 4) // 2))
