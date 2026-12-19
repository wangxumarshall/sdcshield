#!/bin/bash
# 2026-10-26 用户指令：3h stress-ng 共跑环境 farron 性能实测。
# 交付指标：轮数 / SDC 检出数 / farron CPU 占总 CPU 比 / 吞吐占比 / 延迟。
# 形态：①10min stress-ng 独跑基线（吞吐/延迟对照）→ ②3h 共跑（stress-ng 128 核 + farron perf 3h）。
# 监控：monproc.py 每 10s 按进程类差分 CPU 时间 vs /proc/stat 全机 → mon.csv。
# 归档：5h run 的 farron.log 与 runs/ 物证先行移走防覆盖（p_0022.yaml 是 10-25 检出铁证）。
set -u
cd "$(dirname "$0")/../.."          # 仓库根目录
OUT=farron/state_coperf
mkdir -p $OUT
LOG=$OUT/orchestrator.log
log(){ echo "$* $(date '+%F %T')" | tee -a "$LOG"; }

# ---- 预检 ----
[ "$(cat /sys/devices/system/cpu/cpu122/online 2>/dev/null)" = "1" ] || { log "PREFLIGHT FAIL: cpu122 offline"; exit 1; }
pgrep -x sdcshield >/dev/null && { log "PREFLIGHT FAIL: sdcshield 在跑"; exit 1; }
pgrep -x stress-ng >/dev/null && { log "PREFLIGHT FAIL: stress-ng 在跑"; exit 1; }
NF=$(grep -h . /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_max_freq 2>/dev/null | sort -u | wc -l)
[ "$NF" = "1" ] || { log "PREFLIGHT FAIL: fleet 非单一档"; exit 1; }
FLEET=$(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq)
[ "$FLEET" = "1800000" ] || { log "PREFLIGHT FAIL: fleet=$FLEET"; exit 1; }

log "COPERF_START fleet=$FLEET stressng=matrix×128 基线10min+共跑3h"

# ---- 5h run 物证归档（防新 run 覆盖）----
mv farron/state_perf/farron.log farron/state_perf/farron.log.run5h-20261025 2>/dev/null
mv farron/state_perf/runs farron/state_perf/runs_5h_20261025 2>/dev/null

# ---- 资源监控器 ----
setsid nohup python3 farron/monproc.py $OUT/mon.csv 10 > $OUT/monproc.nohup 2>&1 &
MONPID=$!
log "MONITOR_START pid=$MONPID"

# ---- Phase 1：stress-ng 独跑基线 10min ----
log "PHASE1_BASELINE_START stress-ng --matrix 128 10min 独跑"
stress-ng --matrix 128 --timeout 10m --metrics-brief --log-file $OUT/stressng_baseline.log
log "PHASE1_BASELINE_END"

# ---- Phase 2：共跑 3h ----
log "PHASE2_CORUN_START"
setsid nohup stress-ng --matrix 128 --timeout 190m --metrics-brief \
  --log-file $OUT/stressng_main.log > $OUT/stressng_main.nohup 2>&1 &
sleep 5
setsid nohup python3 farron/farron.py perf --hours 3 > farron/state_perf/nohup.log 2>&1 &
log "FARRON_START"

# 等 farron perf 退出（括号正则防 shell 自匹配）
while pgrep -f '[f]arron.py perf' > /dev/null; do sleep 30; done
log "FARRON_END"

# ---- 收尾 ----
pkill -x stress-ng 2>/dev/null
sleep 3
pkill -9 -x stress-ng 2>/dev/null
kill $MONPID 2>/dev/null
log "COPERF_DONE（结果：PERF_RESULT.txt + mon.csv + stressng_{baseline,main}.log）"
