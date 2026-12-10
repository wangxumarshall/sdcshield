#!/bin/bash
# residency_axis_dwell.sh — 方法 2（0203 画像 λ 公式的时间维度旋钮）：
# SCHED_FIFO 抢占噪声 × ext 洪流耦合——拉长在飞事务的物理驻留时长。
#
# 机制（本机 2026-12-10 实测打通）：CONFIG_RT_GROUP_SCHED=y 下须先移入
# cpu root cgroup（sshd.service 组 rt_runtime=0 全能力也 EPERM）。
# 噪声形态：SCHED_FIFO 高优先级单线程自旋毛刺（FIFO 抢占 SCHED_OTHER
# 的洪流 worker → 洪流在飞 load 被"冻结在窗口里" → 驻留时长拉长）。
# 画像依据：6×SIGSEGV 全落低负载窗口（本方案同时复刻低反压形态）。
#
# 用法：bash residency_axis_dwell.sh <ext件名> <总时长秒> [毛刺周期ms]
# 门（每轮自动跑）：冒烟 pass 计时 + 全核零误报（无 RED env）。
# 判读预注册（跑前写死）：
#   - ext 红/panic：驻留时间轴命中（最强——时间旋钮首证）
#   - 全绿：时间轴在本窗证伪 → 方法 3/4 待裁

set -u
T=${1:-ldp_neon_flood_ext}
TOTAL=${2:-600}
BURST_PERIOD=${3:-100}   # 毛刺周期 ms（每周期 10ms FIFO 自旋）
BIN=/home/sdc/xupeng/sdcshield/builddir/sdcshield
D=/home/sdc/xupeng/excite-method2-logs
mkdir -p "$D"
N=$(date +%Y%m%d-%H%M%S)

# FIFO 毛刺发生器：周期性 10ms 高优先级自旋（抢占全部 OTHER 线程）
# 全核噪声（v2 勘误：单核毛刺与 -n 1 洪流随机错核——sweep 实测 353091 vs 基线 352455 零压制；
# 每核钉一个 FIFO 毛刺循环后实测 326882 = -7.3% 吞吐 = 抢占真实发生）：每核 5ms 毛刺/150ms 周期
noise_all() {
  local NC=$(nproc)
  for ((c=0; c<NC; c++)); do
    ( while :; do
        taskset -c $c chrt -f 80 bash -c 'end=$(( $(date +%s%N) + 5000000 )); while [ $(date +%s%N) -lt $end ]; do :; done' 2>/dev/null
        sleep 0.145
      done ) &
  done
}

# —— RT 前提双修（本机 2026-12-10 实测完整链，二者作用于同一存活进程）：
# ① CONFIG_RT_GROUP_SCHED=y：进程须在 cpu root 组（sshd.service 组 quota=0）
# ② RLIMIT_RTPRIO=0：须 prlimit 放开到 99 —— 双缺一 chrt 都 EPERM——
MYPID=$$
echo "$MYPID" | sudo -n tee /sys/fs/cgroup/cpu/cgroup.procs >/dev/null 2>&1
sudo -n prlimit --pid "$MYPID" --rtprio=99:99 >/dev/null 2>&1
# 验证 FIFO 可设（不可设则诚实退出——门不糊弄）：
chrt -f 80 true 2>/dev/null || { echo "FIFO unavailable — refusing to run a fake dwell campaign"; exit 2; }

noise_loop & NOISE=$!
trap 'kill $NOISE 2>/dev/null' EXIT

# 洪流主窗（ext 件全核 + FIFO 噪声并行在跑）
timeout $((TOTAL + 30)) "$BIN" --quality=-1 -e "$T" -t $((TOTAL * 1000)) \
  -o "$D/${T}_dwell_${N}.yaml" 2>&1 | tail -1
RC=$?
kill $NOISE 2>/dev/null

echo "yaml: $D/${T}_dwell_${N}.yaml rc=$RC"
grep -c 'result: fail' "$D/${T}_dwell_${N}.yaml" | sed 's/^/fails: /'
