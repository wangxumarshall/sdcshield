#!/usr/bin/env python3
"""farron 共跑资源监控器（2026-10-26 性能实测）：
按进程类（stress-ng / sdcshield / farron python 驱动）差分累计 CPU 时间，
对照 /proc/stat 全机 busy 时间，每 tick 输出一行 CSV。
用法：python3 monproc.py OUT.csv [间隔秒，默认10]
说明：ipmitool/sudo 等瞬时子进程未分类（计入"其他"，实测 <0.1% 量级）；
差分采样对短命进程只损失最后一个 tick 内的尾部（10s 采样 + 250s 测试寿命，可忽略）。
"""
import os
import sys
import time

CLK = os.sysconf("SC_CLK_TCK")
FIELDS_UTIME = 11   # /proc/pid/stat 去掉 comm 后 fields[11] = utime（第 14 字段）
FIELDS_STIME = 12


def total_busy_jiffies():
    with open("/proc/stat") as f:
        parts = f.readline().split()
    user, nice, system, idle, iowait, irq, softirq, steal = (int(x) for x in parts[1:9])
    return user + nice + system + irq + softirq + steal


def classify():
    """返回 {类: [累计jiffies, 进程数]}。"""
    cls = {"stressng": [0, 0], "sdcshield": [0, 0], "farron": [0, 0]}
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/stat") as f:
                stat = f.read()
            rp = stat.rindex(")")
            comm = stat[stat.index("(") + 1:rp]
            fields = stat[rp + 2:].split()
            jif = int(fields[FIELDS_UTIME]) + int(fields[FIELDS_STIME])
        except (OSError, ValueError, IndexError):
            continue
        if comm.startswith("stress-ng"):     # master=stress-ng，worker=stress-ng-matri 等（comm 截断）
            cls["stressng"][0] += jif
            cls["stressng"][1] += 1
        elif comm == "control":
            # sdcshield fork 的测试子进程被框架改名 "control"（2026-10-26 活体 ps 实锤：
            # child comm=control、398%CPU@cpuset4核；cmdline 仍含 sdcshield 因 fork 继承）。
            # 双条件（comm + cmdline）防误伤同名无关进程。
            try:
                cmd = open(f"/proc/{pid}/cmdline", "rb").read().decode(errors="replace")
            except OSError:
                continue
            if "sdcshield" in cmd:
                cls["sdcshield"][0] += jif
                cls["sdcshield"][1] += 1
        elif comm == "sdcshield":
            cls["sdcshield"][0] += jif
            cls["sdcshield"][1] += 1
        elif comm in ("python3", "python"):
            try:
                cmd = open(f"/proc/{pid}/cmdline", "rb").read().decode(errors="replace")
            except OSError:
                continue
            if "farron.py" in cmd and "monproc" not in cmd:
                cls["farron"][0] += jif
                cls["farron"][1] += 1
    return cls


def main():
    out_csv = sys.argv[1]
    tick = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0
    with open(out_csv, "w") as f:
        f.write("timestamp,total_busy_s,farron_s,stressng_s,sdcshield_s,"
                "farron_proc,sdcshield_proc,stressng_proc\n")
        f.flush()
    last_total = None
    last_cls = None
    while True:
        time.sleep(tick)
        try:
            total = total_busy_jiffies()
            cls = classify()
        except OSError:
            continue
        if last_total is not None:
            tot_s = (total - last_total) / CLK
            row = [time.strftime("%F %T")]
            sums = []
            for k in ("farron", "stressng", "sdcshield"):
                prev = last_cls[k][0] if last_cls else cls[k][0]
                sums.append(max(0, cls[k][0] - prev) / CLK)
            with open(out_csv, "a") as f:
                f.write("%s,%.2f,%.2f,%.2f,%.2f,%d,%d,%d\n"
                        % (row[0], tot_s, sums[0], sums[1], sums[2],
                           cls["farron"][1], cls["sdcshield"][1], cls["stressng"][1]))
        last_total = total
        last_cls = cls


if __name__ == "__main__":
    main()
