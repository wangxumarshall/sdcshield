#!/bin/bash
# sdc_detect.sh — SDC 离线检测
#
# 运行顺序：活跃级用例 → adaptive 系列用例（每个组合算一个用例）→ 基础级用例 → sdc-fuzzing。
#
# 每个用例最多运行 SDC_DETECT_WINDOW 秒（默认 300 秒）。用例一报错，这次运行就结束，
# 记 1 次报错，然后立刻重新运行它；累计到 SDC_DETECT_FAILS 次（默认 10 次）算达标。
# 找到 SDC_DETECT_QUALIFY 个（默认 5 个）达标的用例，整个流程停止。
# 三级都跑完仍不足时，最后运行 sdc-fuzzing，并对它生成的用例使用同样的规则。
#
# 名单来自 farron/Testcase_Pool.md：活跃级取「附一」，按 SVE2、SVE、NEON、非 SIMD 的顺序，
# 只用本机支持的类别；基础级取「二、基础级」；adaptive 取「附二」。
# 本机不能运行的用例（不在 sdcshield --list-tests 输出里的）不运行。
#
# 用法：
#   bash scripts/run/sdc_detect.sh              # 离线检测（默认）
#   bash scripts/run/sdc_detect.sh --dry-run    # 只列出将要运行的用例和顺序，不运行
#   bash scripts/run/sdc_detect.sh --smoke      # 用真的 sdcshield 快速自检（每级最多 2 个用例，每个 3 秒）
#   SDC_BIN=<路径> bash scripts/run/sdc_detect.sh   # 指定 sdcshield 程序
#   其余参数原样透传给 sdcshield（如 --cpuset 0-47）
#
# 可以用环境变量调整的参数：
#   SDC_DETECT_WINDOW        每个用例最长运行的秒数（默认 300）
#   SDC_DETECT_FAILS         达标需要的报错次数（默认 10）
#   SDC_DETECT_QUALIFY       停止整个流程需要的达标用例数（默认 5）
#   SDC_DETECT_LIMIT         每级最多运行几个用例，0 表示不限（默认 0）
#   SDC_DETECT_OUT           结果目录（默认 当前目录下的 sdc-detect-<日期时间>）
#   SDC_DETECT_LIST_FILE     自己指定名单文件，每行一个用例，可以写成 用例名#组合号；
#                            指定后不读三份名单，也不按本机的名单过滤
#   SDC_DETECT_EXTRA_ARGS    额外传给 sdcshield 的参数
#   SDC_DETECT_SKIP_FUZZING  设为 1 时不运行 sdc-fuzzing
#   SDC_DETECT_FUZZ_CMD      运行 sdc-fuzzing 的命令（默认 python3 sdc-fuzzing/sdc-fuzzing）
#
# 结果：结果目录里的 summary.txt。第一行是列名，之后每个用例一行：
#       级别|用例名|组合号|报错次数|用时秒数|结论
#       结论是 达标、有报错未达标、无报错、跳过、未完成 之一。最后一行是 结果|<说明>。
#       每次运行的结果文件和控制台输出也在结果目录里。
# 退出码：0 正常结束（达到停止条件，或全部跑完）；1 准备失败；2 被 Ctrl-C 中断。

set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
POOL=${SDC_DETECT_POOL:-$ROOT/farron/Testcase_Pool.md}   # 用 SDC_DETECT_POOL 可以换一份名单（自检时用）

usage() {
    sed -n '2,36p' "$0" | sed 's/^# \{0,1\}//'
}

die() {
    echo "FATAL: $*" >&2
    exit 1
}

SMOKE=0
DRY=0
PASSTHROUGH=()
for a in "$@"; do
    case "$a" in
        --smoke) SMOKE=1 ;;
        --dry-run) DRY=1 ;;
        -h|--help) usage; exit 0 ;;
        *) PASSTHROUGH+=("$a") ;;
    esac
done

if [ "$SMOKE" = 1 ]; then
    : "${SDC_DETECT_WINDOW:=3}" "${SDC_DETECT_FAILS:=2}" "${SDC_DETECT_QUALIFY:=2}"
    : "${SDC_DETECT_LIMIT:=2}" "${SDC_DETECT_SKIP_FUZZING:=1}"
fi
WINDOW=${SDC_DETECT_WINDOW:-300}
FAILS=${SDC_DETECT_FAILS:-10}
QUALIFY=${SDC_DETECT_QUALIFY:-5}
LIMIT=${SDC_DETECT_LIMIT:-0}
SKIP_FUZZING=${SDC_DETECT_SKIP_FUZZING:-}
FUZZ_CMD=${SDC_DETECT_FUZZ_CMD:-python3 sdc-fuzzing/sdc-fuzzing}
for v in WINDOW FAILS QUALIFY LIMIT; do
    [[ "${!v}" =~ ^[0-9]+$ ]] || die "WINDOW、FAILS、QUALIFY、LIMIT 必须是非负整数"
done
[ "$WINDOW" -ge 1 ] && [ "$FAILS" -ge 1 ] && [ "$QUALIFY" -ge 1 ] || die "WINDOW、FAILS、QUALIFY 都必须至少是 1"
read -r -a EXTRA_ARGS <<< "${SDC_DETECT_EXTRA_ARGS:-}"

# ---------------- 找 sdcshield 程序 ----------------
if [ -n "${SDC_BIN:-}" ]; then
    BIN="$SDC_BIN"
else
    BIN=""
    for c in "$ROOT/builddir/sdcshield" "$ROOT/builddir-gcc/sdcshield"; do
        if [ -x "$c" ]; then BIN="$c"; break; fi
    done
fi
[ -n "${BIN:-}" ] && [ -x "$BIN" ] \
    || die "找不到可以运行的 sdcshield 程序。请先构建（见 README「从源码构建」），或者用 SDC_BIN=<路径> 指定。"

# ---------------- 结果目录 ----------------
OUT=${SDC_DETECT_OUT:-"$PWD/sdc-detect-$(date +%Y%m%d-%H%M%S)"}
mkdir -p "$OUT" || die "无法创建结果目录 $OUT"
SUMMARY="$OUT/summary.txt"
LIST="$OUT/list.txt"
cd "$ROOT" || die "无法进入仓库根目录 $ROOT"

# adaptive 系列每个用例的组合数，与 README「压测的整体运行方法」的表格一致
declare -A COMBOS=(
    [adaptive_mem_sdc]=54
    [adaptive_ldp_stp]=54
    [adaptive_l3_sdc]=21
    [adaptive_ldp_stp_intr]=27
    [adaptive_ldp_stp_intr_l2]=27
    [adaptive_ldp_stp_0203]=135
)

# ---------------- 生成名单 ----------------
# 打印 md 文件里某个标题之后的第一个代码块
md_block() {
    awk -v h="$1" 'index($0, h) == 1 { f = 1; next }
        f && /^```/ { c++; next }
        f && c == 1 { print }
        f && c == 2 { exit }' "$POOL"
}

runnable() {
    grep -qx "$1" "$OUT/runnable.txt"
}

declare -A EMITTED
emit() {   # 级别 用例名 组合号
    local lvl=$1
    if [ "$LIMIT" -gt 0 ] && [ "${EMITTED[$lvl]:-0}" -ge "$LIMIT" ]; then
        return
    fi
    EMITTED[$lvl]=$(( ${EMITTED[$lvl]:-0} + 1 ))
    echo "$1|$2|$3" >> "$LIST"
}

: > "$LIST"
if [ -n "${SDC_DETECT_LIST_FILE:-}" ]; then
    [ -r "$SDC_DETECT_LIST_FILE" ] || die "读不到名单文件 $SDC_DETECT_LIST_FILE"
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%$'\r'}"
        line="${line#"${line%%[![:space:]]*}"}"
        [ -z "$line" ] && continue
        case "$line" in \#*) continue ;; esac
        name=${line%%#*}
        combo="-"
        if [[ "$line" == *"#"* ]]; then combo=${line#*#}; fi
        [[ "$name" =~ ^[a-z0-9_]+$ ]] || die "名单文件里有认不出的一行：$line"
        [[ "$combo" == "-" || "$combo" =~ ^[0-9]+$ ]] || die "名单文件里的组合号不是数字：$line"
        emit "自定义" "$name" "$combo"
    done < "$SDC_DETECT_LIST_FILE"
else
    "$BIN" --quality=-1 --list-tests > "$OUT/runnable.txt" 2>/dev/null \
        || die "sdcshield --list-tests 执行失败"
    [ -s "$OUT/runnable.txt" ] || die "sdcshield --list-tests 的输出为空"

    # 本机支持的指令类别，顺序就是运行的先后
    FEATURES=$(grep -m1 '^Features' /proc/cpuinfo 2>/dev/null | cut -f2)
    has_feat() { case " $FEATURES " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }
    CLASS_ORDER=()
    has_feat sve2 && CLASS_ORDER+=(sve2)
    has_feat sve && CLASS_ORDER+=(sve)
    has_feat asimd && CLASS_ORDER+=(neon)
    CLASS_ORDER+=(nonsimd)

    ACTIVE=$(md_block "## 附一")
    for cls in "${CLASS_ORDER[@]}"; do
        while read -r n; do
            [ -n "$n" ] || continue
            runnable "$n" && emit "活跃级" "$n" "-"
        done < <(echo "$ACTIVE" | awk -v c="$cls" '$2 == c { print $1 }')
    done

    while read -r n; do
        [ -n "$n" ] || continue
        n=${n%% *}
        count=${COMBOS[$n]:-0}
        runnable "$n" || continue
        if [ "$count" -gt 0 ]; then
            for (( c = 0; c < count; c++ )); do
                emit "adaptive" "$n" "$c"
            done
        else
            # 不在组合数表里的用例（例如 sdc-fuzzing 生成、并在检出测试里证明有效后加入名单的用例）按单个用例运行
            emit "adaptive" "$n" "-"
        fi
    done < <(md_block "## 附二" | awk 'NF { print $1 }')

    while read -r n; do
        [ -n "$n" ] || continue
        runnable "$n" && emit "基础级" "$n" "-"
    done < <(sed -n '/^## 二、基础级/,/^## 三、/p' "$POOL" \
             | grep -oE '`[a-z0-9_]+`' | tr -d '`' | awk '!seen[$0]++')
fi

if [ "$DRY" = 1 ]; then
    echo "sdcshield : $BIN"
    echo "将要运行 : $(wc -l < "$LIST") 个用例（每个最多 $WINDOW 秒；报错 $FAILS 次算达标；找到 $QUALIFY 个达标的用例就停止）"
    awk -F'|' '{ printf "%s\t%s\t%s\n", $1, $2, $3 }' "$LIST"
    exit 0
fi

# ---------------- 运行 ----------------
# 判断一次运行的结果：fail（报错）、pass（没有报错）、skip（被跳过）、incomplete（没有留下完整结果）
classify_run() {   # 结果文件 退出码
    local yaml=$1 rc=$2
    if [ -n "$yaml" ] && grep -qE '^[^#]*result: (fail|crash)' "$yaml" 2>/dev/null; then echo fail; return; fi
    if [ -n "$yaml" ] && grep -qE '^exit: (fail|crash)' "$yaml" 2>/dev/null; then echo fail; return; fi
    if [ -n "$yaml" ] && grep -qE '^[^#]*result: skip' "$yaml" 2>/dev/null; then echo skip; return; fi
    if [ "$rc" -eq 0 ] && [ -s "$yaml" ]; then echo pass; return; fi
    echo incomplete
}

CHILD=""
INTERRUPTED=0
on_signal() {
    INTERRUPTED=1
    return 0
}
trap 'on_signal' INT
trap 'on_signal' TERM

# 在后台启动命令并等待它结束，这样收到 Ctrl-C 时能先通知正在运行的子进程。
# 用 & 启动的子进程默认忽略 SIGINT，这里先恢复成默认处理，Ctrl-C 才能传到 sdcshield。
run_child() {
    CHILD=""
    ( trap - INT; exec "$@" ) </dev/null &
    CHILD=$!
    local rc=0
    wait "$CHILD" || rc=$?
    if [ "$INTERRUPTED" = 1 ]; then
        kill -INT "$CHILD" 2>/dev/null
        wait "$CHILD" 2>/dev/null
    fi
    CHILD=""
    return $rc
}

IDX=0
QUAL=0
STOPPED=0

# 运行一个用例的时间窗，向 summary.txt 写一行；达标时返回 0
run_window() {   # 级别 用例名 组合号
    local lvl=$1 name=$2 combo=$3
    local start=$SECONDS deadline=$(( SECONDS + WINDOW )) fails=0 verdict="" k=0 yaml rc r left incomplete=0
    local envv=()
    if [ "$combo" != "-" ]; then
        envv=("${name^^}_COMBO=$combo")
    fi
    while :; do
        left=$(( deadline - SECONDS ))
        [ "$left" -ge 1 ] || break
        k=$(( k + 1 ))
        suffix=""
        [ "$combo" != "-" ] && suffix="_c$combo"
        yaml="$OUT/$(printf '%03d' "$IDX")_${name}${suffix}.$k.yaml"
        rc=0
        run_child env ${envv[@]+"${envv[@]}"} timeout -s INT "$(( left + 30 ))" "$BIN" \
            --quality=-1 -e "$name" -t "$(( left * 1000 ))" -Y -o "$yaml" \
            ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} ${PASSTHROUGH[@]+"${PASSTHROUGH[@]}"} \
            > "$yaml.console" 2>&1 || rc=$?
        r=$(classify_run "$yaml" "$rc")
        case "$r" in
            fail)
                fails=$(( fails + 1 ))
                if [ "$fails" -ge "$FAILS" ]; then
                    verdict="达标"
                    break
                fi ;;
            pass)
                if [ "$fails" -gt 0 ]; then verdict="有报错未达标"; else verdict="无报错"; fi
                break ;;
            skip) verdict="跳过"; break ;;
            *)    incomplete=1; break ;;
        esac
        [ "$INTERRUPTED" = 1 ] && break
    done
    if [ -z "$verdict" ]; then
        if [ "$INTERRUPTED" = 1 ] || [ "$incomplete" = 1 ]; then
            verdict="未完成"
        elif [ "$fails" -gt 0 ]; then
            verdict="有报错未达标"
        else
            verdict="无报错"
        fi
    fi
    local line="$lvl|$name|$combo|$fails|$(( SECONDS - start ))|$verdict"
    echo "$line" >> "$SUMMARY"
    echo "  $line"
    [ "$verdict" = "达标" ]
}

process() {   # 级别 用例名 组合号
    IDX=$(( IDX + 1 ))
    if run_window "$@"; then
        QUAL=$(( QUAL + 1 ))
    fi
    if [ "$QUAL" -ge "$QUALIFY" ]; then
        STOPPED=1
    fi
}

run_fuzzing() {
    echo "== 运行 sdc-fuzzing：$FUZZ_CMD"
    local rc=0 gen n
    # 加 --no-detect：sdc-fuzzing 自带的检出测试每个用例最多要 5 分钟；这里生成的用例由本脚本
    # 按同样的时间窗规则运行（见下面的 process），不重复做一遍
    run_child bash -c "$FUZZ_CMD --no-detect" || rc=$?
    if [ "$rc" -ne 0 ]; then
        FUZZ_NOTE="；sdc-fuzzing 运行失败（退出码 $rc）"
        echo "  sdc-fuzzing 运行失败，退出码 $rc"
        return 0
    fi
    FUZZ_NOTE="；sdc-fuzzing 已运行"
    gen=$(grep -hoE 'DECLARE_TEST\(sdc_fuzzing_[a-z0-9_]+' "$ROOT"/tests/cpu/sdc_fuzzing/*.cpp 2>/dev/null \
          | sed 's/DECLARE_TEST(//' | awk '!seen[$0]++')
    for n in $gen; do
        runnable "$n" || continue
        process "sdc-fuzzing" "$n" "-"
        [ "$STOPPED" = 1 ] && return 0
        [ "$INTERRUPTED" = 1 ] && return 0
    done
    return 0
}

echo "sdcshield : $BIN"
echo "名单      : $(wc -l < "$LIST") 个用例（$LIST）"
echo "规则      : 每个用例最多 $WINDOW 秒；报错 $FAILS 次算达标；找到 $QUALIFY 个达标的用例就停止"
echo "结果目录  : $OUT"
echo "# 级别|用例名|组合号|报错次数|用时秒数|结论" > "$SUMMARY"

while IFS='|' read -r lvl name combo; do
    process "$lvl" "$name" "$combo"
    [ "$STOPPED" = 1 ] && break
    [ "$INTERRUPTED" = 1 ] && break
done < "$LIST"

FUZZ_NOTE=""
if [ "$INTERRUPTED" != 1 ] && [ "$STOPPED" != 1 ] && [ "$SKIP_FUZZING" != 1 ]; then
    run_fuzzing
fi

if [ "$INTERRUPTED" = 1 ]; then
    FINAL="被中断"
    RC=2
elif [ "$STOPPED" = 1 ]; then
    FINAL="已找到 $QUAL 个达标的用例，停止"
    RC=0
else
    FINAL="未找到 $QUALIFY 个达标的用例（找到 $QUAL 个）$FUZZ_NOTE"
    RC=0
fi
echo "结果|$FINAL" >> "$SUMMARY"
echo "结果: $FINAL"
echo "结果文件: $SUMMARY"
exit "$RC"
