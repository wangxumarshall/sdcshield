"""farron 日志预筛（用户 2026-10-25 优化指令）：SDC 故障核常产生大量软件报错——
先阅览内核日志与系统日志，识别"产生大量错误的核心"，将其隔离出可靠池并进入深测。

证据源（本机 2026-10-25 实测）：
① kdump vmcore-dmesg（/home/sdc/vmcore/*/vmcore-dmesg.txt，可读者）：Oops 块的
   "CPU: N PID: ... Comm: ..." 行 = 直接按核归因——本机 3 枚可读 dmesg 中 CPU: 122 共 6 次
   （9-29×1 + 9-30×2 + 10-09×3），是历史崩溃归因 122 的一手证据；
② 当前 boot journalctl -k：Oops 块同样含 CPU: N 直接归因；用户态 segfault 行无 CPU 字段
   （本机当前 boot 实测 0 条内核 segfault 记录——123 次 SIGSEGV 风暴未被内核日志收录，
   此路径在本机暂无产出，保留通用性）；MCE/EDAC 行仅计数。
"""
import glob
import os
import re
import subprocess

CPU_RE = re.compile(r"\bCPU: (\d+)\b")
SEGFAULT_RE = re.compile(r"(\S+)\[(\d+)\]: segfault at")
OOPS_RE = re.compile(r"Internal error: Oops|BUG:|Unable to handle|general protection fault")
MCE_RE = re.compile(r"mce|Hardware Error|EDAC", re.I)


def extract_cpu_counts(text):
    """从崩溃转储文本提取全部 'CPU: N' 归因（'CPU: All CPU(s)...' 自然排除）。纯函数。"""
    counts = {}
    for m in CPU_RE.finditer(text):
        c = int(m.group(1))
        counts[c] = counts.get(c, 0) + 1
    return counts


def scan_lines(lines):
    """扫描内核日志行：Oops 块内 10 行首现的 CPU: N 记直接归因；segfault 行记
    (comm, pid)（内核不记 CPU，无法直接归因）；MCE/EDAC 行计数。纯函数。"""
    direct = {}
    segfaults = []
    mce = 0
    for i, line in enumerate(lines):
        if OOPS_RE.search(line):
            for j in range(i, min(i + 10, len(lines))):
                m = CPU_RE.search(lines[j])
                if m:
                    c = int(m.group(1))
                    direct[c] = direct.get(c, 0) + 1
                    break
        sm = SEGFAULT_RE.search(line)
        if sm:
            segfaults.append((sm.group(1), int(sm.group(2))))
        if MCE_RE.search(line):
            mce += 1
    return {"direct": direct, "segfaults": segfaults, "mce": mce}


def scan_dmesg_files(vmcore_dir=""):
    """扫描可读 vmcore-dmesg 转储：崩溃转储整体即 Oops 语境，计全部 CPU: N 行。
    返回 ({core: 次数}, 可读文件数)。vmcore_dir 为空（没有配置）时不扫描。"""
    counts = {}
    files = 0
    if not vmcore_dir:
        return counts, files
    for path in sorted(glob.glob(os.path.join(vmcore_dir, "*", "vmcore-dmesg.txt"))):
        try:
            text = open(path, errors="replace").read()
        except OSError:
            continue
        files += 1
        for c, n in extract_cpu_counts(text).items():
            counts[c] = counts.get(c, 0) + n
    return counts, files


def scan_journal(since=None):
    """当前 boot 内核日志扫描（journalctl -k -b 0）。"""
    cmd = ["journalctl", "-k", "-b", "0", "--no-pager", "-o", "short-iso"]
    if since:
        cmd += ["--since", since]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=60).stdout
    except Exception:
        return {"direct": {}, "segfaults": [], "mce": 0}
    return scan_lines(out.splitlines())


def prescreen(vmcore_dir="", since=None):
    """预筛汇总：vmcore-dmesg 直接归因 + journal（Oops 归因 / segfault / MCE）。"""
    dmesg_counts, files = scan_dmesg_files(vmcore_dir)
    j = scan_journal(since)
    direct = dict(dmesg_counts)
    for c, n in j["direct"].items():
        direct[c] = direct.get(c, 0) + n
    return {"direct": direct, "dmesg_files": files,
            "segfaults": j["segfaults"], "mce": j["mce"]}
