#!/bin/bash
# bootstrap.sh — 新环境一键构建入口（本地自闭环 + vendored 优先双硬约束）。
#
# 为什么存在: 新环境的两大静默陷阱——
#   ① install/ 前缀不入 git（各包自带 .gitignore），必须现场从仓内 tarball
#      构建；② meson 对 vendored 的裁决是 setup 期一次性文件探测
#      （test -f third-party/*/install/lib/*.a），结果缓存在 builddir——
#      先 setup 后补依赖而不 --reconfigure 会静默沿用旧裁决。且缺 install/
#      时构建照样绿（graceful degradation）：系统有 openssl-devel 就回退系统
#      库，没有就悄悄禁用整族测试。「构建 exit 0」完全不等于「用上了
#      third-party」，对人类和 AI 都是无症状跳步。
# 本入口把顺序固化为 硬约束（依赖 → setup/reconfigure → 构建 → 校验门），
# 并把成功定义成可验证判据，让「优先使用 third-party」从软要求变成机器
# 可查的门：任何一步判据缺失即 exit 1。
#
# 本地自闭环（零外部下载）: 五个依赖全部从仓内 tarball 解压构建
# （openssl/openblas/sleef/isa-l/acl 各自 build.sh，均无网络命令——已逐
# 脚本 grep 实证）；eigen5/arm-opt/pocketfft 源码直接入仓；系统无 meson
# 时自动改用仓内 third-party/meson/meson-0.59.4（纯 Python）。全程唯一
# 依赖的是 OS 自带工具链（gcc/cmake/make/perl/python3/bash）。
#
# 校验判据（全部基于当前构建产物，不用 meson 历史日志——meson-log.txt 跨
# reconfigure 累积，旧会话的 "Using vendored" 字样会掩盖本次失败）:
#   ① builddir/build.ninja 含各 vendored 路径（链接参数/头文件路径的落点）
#   ② ldd 无 libcrypto.so（vendored openssl 为静态归档）
#   ③ --quality=-1 --list-tests 列出 openblas_/sleef_/acl_gemm/isal_ 族
#
# 用法: ./scripts/bootstrap.sh [meson setup 额外参数透传]
# 环境: JOBS=... 传给依赖 build.sh（默认 nproc/2，共享服务器上限保护）;
#       SDC_BUILD_JOBS 透传 scripts/build.sh。
# 边界: 仅 aarch64（五个 build.sh 均为 linux-aarch64 目标；x86-64 参考架构
#       按 README 直接 meson setup，本入口不触碰）。对已配置的 builddir 走
#       --reconfigure（保留原 buildtype 等选项，仅重跑探测破缓存）。

set -euo pipefail
cd "$(dirname "$0")/.."

[ "$(uname -m)" = aarch64 ] || {
    echo "bootstrap.sh: 仅面向 aarch64（vendored build.sh 均为 linux-aarch64 目标）。" >&2
    echo "  x86-64 参考架构: 按 README 直接 meson setup builddir --buildtype=release。" >&2
    exit 2
}

JOBS=${JOBS:-$(( $(nproc 2>/dev/null || echo 4) / 2 ))}
case "$JOBS" in ''|*[!0-9]*) echo "bootstrap.sh: 无效 JOBS='$JOBS'（需正整数）" >&2; exit 2 ;; esac
[ "$JOBS" -ge 1 ] || JOBS=1

# --- ① vendored 依赖：从仓内 tarball 本地构建（幂等，install/ 工件在即秒过） ---
for dep in openssl openblas sleef isa-l acl; do
    log="/tmp/sdc-bootstrap-$dep.log"
    echo "[bootstrap] dep $dep (JOBS=$JOBS)..."
    if JOBS="$JOBS" bash "third-party/$dep/build.sh" >"$log" 2>&1; then
        echo "[bootstrap] dep $dep: $(tail -1 "$log")"
    else
        echo "[bootstrap] dep $dep 构建失败，日志尾 10 行（$log）:" >&2
        tail -10 "$log" >&2
        exit 1
    fi
done

# --- ② meson setup / --reconfigure（重跑 vendored 探测，破 builddir 缓存） ---
if command -v meson >/dev/null 2>&1; then
    MESON=(meson)
else
    vendored_meson=third-party/meson/meson-0.59.4/meson.py
    echo "[bootstrap] 系统无 meson，使用仓内 $vendored_meson"
    MESON=(python3 "$vendored_meson")
fi
if [ -f builddir/build.ninja ]; then
    echo "[bootstrap] meson setup --reconfigure builddir（重跑 vendored 探测）"
    "${MESON[@]}" setup --reconfigure builddir "$@"
else
    echo "[bootstrap] meson setup builddir --buildtype=release"
    "${MESON[@]}" setup builddir --buildtype=release "$@"
fi

# --- ③ 构建（并行度保护统一走 scripts/build.sh） ---
bash scripts/build.sh

# --- ④ vendored 硬校验门 ---
fail=0
for needle in \
    "third-party/openssl/install" \
    "third-party/isa-l/install" \
    "third-party/openblas/install" \
    "third-party/sleef/install" \
    "third-party/acl/install" \
    "third-party/arm-opt" \
    "third-party/eigen5"
do
    if grep -q "$needle" builddir/build.ninja; then
        echo "[gate] ✓ $needle 已链入 build.ninja"
    else
        echo "[gate] ✗ $needle 未出现在 builddir/build.ninja" >&2
        fail=1
    fi
done

if ldd builddir/sdcshield | grep -q "libcrypto.so"; then
    echo "[gate] ✗ 动态链接了系统 libcrypto.so（vendored openssl 应为静态归档）" >&2
    fail=1
else
    echo "[gate] ✓ 无动态 libcrypto.so（openssl 为 vendored 静态链入）"
fi

for pat in "openblas_" "sleef_" "acl_gemm" "isal_"; do
    n=$(./builddir/sdcshield --quality=-1 --list-tests 2>/dev/null | grep -c "$pat" || true)
    if [ "${n:-0}" -ge 1 ]; then
        echo "[gate] ✓ 测试族 $pat: $n 例在册"
    else
        echo "[gate] ✗ 测试族 $pat 缺失（setup 期被禁用?）" >&2
        fail=1
    fi
done

if [ "$fail" = 0 ]; then
    echo "[bootstrap] OK: 本地自闭环构建完成，vendored 优先已验证 → builddir/sdcshield"
else
    echo "[bootstrap] FAIL: vendored 校验门未通过（见上）。排查: third-party/*/install/ 工件、meson setup --reconfigure。" >&2
    exit 1
fi
