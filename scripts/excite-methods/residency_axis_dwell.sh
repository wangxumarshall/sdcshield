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
#   （注：第 3 参 BURST_PERIOD 当前未接线——毛刺形态写死 5ms/150ms 实证口径，
#    调它不生效；如实记档，接线需另过门验。）
# 门（每轮自动跑）：FIFO 可设验证 + 噪声心跳自证（chrt 成功才 touch 的心跳
#   文件，2s 窗内 ≥90% 核新鲜，不满足诚实退出拒绝假战役）+ 主窗全核零误报
#   （无 RED env）。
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
# v3 勘误（2026-12-11 短门实锤）：原版调用处写 noise_loop（定义名 noise_all）→ bash 报
# "command not found" 但 set -u 不中断 → 46995fde 版噪声从未启动过（"60s 门零误报"
# 实为无噪声普通洪流窗）。修 = 主 shell 直接收集每核循环 pid（不再套后台函数子
# shell——那个 & 的 pid 在 spawn 完孙循环后即退出，trap 杀它是杀一个死 pid，
# 64 个孙循环全部泄漏成孤儿）。
NOISE_PIDS=()
HB=/tmp/dwell_hb_${N}
mkdir -p "$HB"
noise_start() {
  local NC=$(nproc) c
  for ((c=0; c<NC; c++)); do
    # 离线核跳过（taskset -c <offline> 报 Invalid argument——本机 179 常态离线）
    if [ -r /sys/devices/system/cpu/cpu$c/online ] && [ "$(cat /sys/devices/system/cpu/cpu$c/online 2>/dev/null)" != "1" ]; then
      continue
    fi
    # 心跳自报（v3）：chrt 成功才 touch——心跳文件新鲜度 = FF 毛刺每轮真实发生。
    # （外部 ps 快照对 5ms 短命 FF 进程失明——实测 20 次全空而 chrt 零失败，
    #  上会话"抓不到 FF = 噪声没跑"的判据是瞎的，心跳法替代。）
    ( while :; do
        taskset -c $c chrt -f 80 bash -c 'end=$(( $(date +%s%N) + 5000000 )); while [ $(date +%s%N) -lt $end ]; do :; done' 2>/dev/null \
          && touch "$HB/$c"
        sleep 0.145
      done ) &
    NOISE_PIDS+=($!)
  done
}
noise_stop() {
  [[ ${#NOISE_PIDS[@]} -gt 0 ]] || return 0
  kill "${NOISE_PIDS[@]}" 2>/dev/null
  sleep 0.2
  kill -9 "${NOISE_PIDS[@]}" 2>/dev/null
  NOISE_PIDS=()
}

# —— RT 前提双修（本机 2026-12-10 实测完整链，二者作用于同一存活进程）：
# ① CONFIG_RT_GROUP_SCHED=y：进程须在 cpu root 组（sshd.service 组 quota=0）
# ② RLIMIT_RTPRIO=0：须 prlimit 放开到 99 —— 双缺一 chrt 都 EPERM——
MYPID=$$
echo "$MYPID" | sudo -n tee /sys/fs/cgroup/cpu/cgroup.procs >/dev/null 2>&1
sudo -n prlimit --pid "$MYPID" --rtprio=99:99 >/dev/null 2>&1
# 验证 FIFO 可设（不可设则诚实退出——门不糊弄）：
chrt -f 80 true 2>/dev/null || { echo "FIFO unavailable — refusing to run a fake dwell campaign"; exit 2; }

noise_start
trap 'noise_stop; rm -rf "$HB"' EXIT

# 噪声在位自证（v3 心跳版）：spawn 后 3s，最近 2s 内刷新过心跳的核 ≥ 90%
# （每核 150ms 周期 × chrt 成功才 touch——心跳新鲜 = FF 毛刺真实在发生；
#   窗口须完全落在 spawn 之后——v3.1 勘误：原 sleep 2 + '-3 seconds' 回溯
#   到 spawn 前恒真，门被弱化）。
# 不满足即诚实退出，拒绝假战役。
# ⚠ 外部验证者注意：交互 shell 里 find 常是 bfs 别名——bfs 不认 GNU 的
#   -newermt '-2 seconds' 相对时间，报错吞 stderr 后恒 0 行 = 假"心跳停"。
#   外部核验必须用 /usr/bin/find 全路径（2026-12-11 实测踩穿）。
sleep 3
SPAWNED=${#NOISE_PIDS[@]}
FRESH=$(/usr/bin/find "$HB" -newermt '-2 seconds' 2>/dev/null | wc -l)
[[ $FRESH -ge $((SPAWNED * 9 / 10)) ]] || { echo "noise heartbeat fresh=$FRESH/$SPAWNED — refusing fake dwell campaign"; exit 3; }

# 洪流主窗（ext 件全核 + FIFO 噪声并行在跑）
timeout $((TOTAL + 30)) "$BIN" --quality=-1 -e "$T" -t $((TOTAL * 1000)) \
  -o "$D/${T}_dwell_${N}.yaml" 2>&1 | tail -1
RC=$?
noise_stop

echo "yaml: $D/${T}_dwell_${N}.yaml rc=$RC"
grep -c 'result: fail' "$D/${T}_dwell_${N}.yaml" | sed 's/^/fails: /'
