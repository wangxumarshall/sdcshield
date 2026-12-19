#!/bin/bash
# method2_campaign_8h.sh — 方法 2 战役驱动（四件 × 2h 轮换 × FIFO 驻留噪声）
#
# 判读预注册（docs/superpowers/plans/2026-12-10-method2-residency-dwell.md）：
#   - 洪流件红/panic：驻留时间轴命中（时间旋钮首证——本方法独家判据）
#   - 全绿：本窗时间轴证伪 → 方法 3/4 待裁
#
# 发起（完全脱离会话，断网/会话死不影响）：
#   setsid nohup bash method2_campaign_8h.sh >/dev/null 2>&1 &
#
# 断链防护：t=0 一次 RT 双修（sudo timestamp 此刻新鲜），四臂编排器
# 子进程全继承（cgroup fork 继承 + RLIMIT_RTPRIO execve 继承）——之后
# sudo timestamp 过期时编排器自身的 sudo -n 失败只是冗余保险失效，
# 继承链仍在，chrt 验证不断链。

set -u
S=/home/sdc/xupeng/sdcshield/scripts/excite-methods/residency_axis_dwell.sh
D=/home/sdc/xupeng/excite-method2-logs
mkdir -p "$D"
LOG=$D/campaign8h_$(date +%Y%m%d-%H%M%S).log
# trampoline 臂验证窗压到 1s（0203 方案同口径——panic 抢时间，20s 出圈
# 可能活不到自己的比对点）；其余三件不读此 env 不受影响
export TRPF_EXT_VERIFY_SEC=1

# —— t=0 一次 RT 双修 + 自验（失败即写 FATAL 退出，不跑假臂）：
echo $$ | sudo -n tee /sys/fs/cgroup/cpu/cgroup.procs >/dev/null 2>&1
sudo -n prlimit --pid $$ --rtprio=99:99 >/dev/null 2>&1
if ! chrt -f 80 true 2>/dev/null; then
  echo "FATAL: t=0 RT 双修失败（sudo -n 或 cgroup 写入）— 战役拒绝起跑 $(date)" >> "$LOG"
  exit 2
fi

{
echo "=== CAMPAIGN START $(date) pid=$$ 179离线口径 ==="
for T in ldp_neon_flood_ext tls_neon_flood_ext trampoline_flood_ext rw_l2_slide_ext; do
  echo "=== ARM $T start $(date) ==="
  bash "$S" "$T" 7200
  echo "=== ARM $T end rc=$? $(date) ==="
done
echo "=== CAMPAIGN COMPLETE $(date) ==="
} >> "$LOG" 2>&1
