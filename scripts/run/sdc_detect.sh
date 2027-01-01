#!/bin/bash
# sdc_detect.sh — 按芯片型号一键 SDC 离线检测（客户入口）
#
# 用法：
#   sdc_detect.sh <920|920b|920f|950> [full] [--dry-run|--smoke] [透传参数…]
#   sdc_detect.sh                      # 不带型号：按 /proc/cpuinfo Features 自动识别
#   sdc_detect.sh 920                  # 920 默认：NEON + eigen 类用例
#   sdc_detect.sh 920b                 # 920b 默认：SVE + zlib（zlib/zstd/zfuzz）类用例
#   sdc_detect.sh 920f                 # 920f 默认：SVE2 + SVE + SME 类用例
#   sdc_detect.sh 950                  # 950 默认：SVE2 + SVE + zlib 类用例
#   sdc_detect.sh <型号> full          # 该型号支持的全部编译用例 + adaptive 组合 + sdc-fuzzing
#   sdc_detect.sh <型号> --dry-run     # 只打印清单/报告和将要运行的用例，不运行
#   sdc_detect.sh <型号> --smoke       # 快速自检（每个类别最多 2 个用例，每个 3 秒）
#   SDC_BIN=<路径> sdc_detect.sh …     # 指定 sdcshield 程序
#   其余参数原样透传给 sdcshield（如 --cpuset 0-47）
#
# 用例来源有两份并分别报告：
#   源码全量：sdc_detect_manifest.tsv（由 scripts/run/gen_sdc_detect_manifest.py 扫描
#             DECLARE_TEST 生成，随包携带；新增用例后构建/打包会自动刷新）
#   二进制全量：sdcshield --list-tests-isa（所有已编译测试的 ISA 元数据）
# 执行集取两者交集，再按型号能力与类别筛选；实际运行还要求出现在 --list-tests 里。
#
# 自动识别的型号依据（按顺序）：Features 含 sme→920f，含 sve2→950，含 sve→920b，否则 920。
# 显式型号参数优先于自动识别。
#
# 每个用例最多运行 SDC_DETECT_WINDOW 秒（默认 300 秒）。用例一报错，这次运行就结束，
# 记 1 次报错，然后立刻重新运行它；累计到 SDC_DETECT_FAILS 次（默认 10 次）算达标。
# 找到 SDC_DETECT_QUALIFY 个（默认 5 个）达标的用例，整个流程停止。
# full 模式跑完仍未达标时，若源码树存在 sdc-fuzzing 则运行它并对生成用例使用同样规则；
# 随包环境没有 sdc-fuzzing 时自动跳过并说明。
#
# 可以用环境变量调整的参数：
#   SDC_DETECT_WINDOW        每个用例最长运行的秒数（默认 300）
#   SDC_DETECT_FAILS         达标需要的报错次数（默认 10）
#   SDC_DETECT_QUALIFY       停止整个流程需要的达标用例数（默认 5）
#   SDC_DETECT_LIMIT         每个类别最多运行几个用例，0 表示不限（默认 0）
#   SDC_DETECT_OUT           结果目录（默认 当前目录下的 sdc-detect-<日期时间>）
#   SDC_DETECT_MANIFEST      源码清单路径（默认随脚本目录或 scripts/run/ 下的 tsv）
#   SDC_DETECT_LIST_FILE     自己指定名单文件，每行一个用例，可以写成 用例名#组合号；
#                            指定后跳过型号/类别筛选，但不跳过本机可运行性检查
#   SDC_DETECT_EXTRA_ARGS    额外传给 sdcshield 的参数
#   SDC_DETECT_SKIP_FUZZING  设为 1 时不运行 sdc-fuzzing
#   SDC_DETECT_FUZZ_CMD      运行 sdc-fuzzing 的命令（默认 python3 sdc-fuzzing/sdc-fuzzing）
#   SDC_DETECT_FEATURES      覆盖 /proc/cpuinfo 的 Features 行（自检用）
#
# 结果：结果目录里的 summary.txt。第一行是列名，之后每个用例一行：
#       级别|用例名|组合号|报错次数|用时秒数|结论
#       结论是 达标、有报错未达标、无报错、跳过、未完成 之一。最后一行是 结果|<说明>。
#       报告写入 report.txt，差集完整列表写入 report-ids.txt。
# 退出码：0 正常结束（达到停止条件，或全部跑完）；1 准备失败；2 被 Ctrl-C 中断。

set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [ -f "$SCRIPT_DIR/sdcshield" ]; then
    # 随包布局：脚本、sdcshield、清单在同一目录
    ROOT="$SCRIPT_DIR"
    PACKAGED=1
    DEFAULT_MANIFEST="$SCRIPT_DIR/sdc_detect_manifest.tsv"
else
    ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
    PACKAGED=0
    DEFAULT_MANIFEST="$ROOT/scripts/run/sdc_detect_manifest.tsv"
fi
MANIFEST=${SDC_DETECT_MANIFEST:-$DEFAULT_MANIFEST}

usage() {
    sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
}

die() {
    echo "FATAL: $*" >&2
    exit 1
}

MODEL=""
MODE="default"
SMOKE=0
DRY=0
PASSTHROUGH=()
for a in "$@"; do
    case "$a" in
        --smoke) SMOKE=1 ;;
        --dry-run) DRY=1 ;;
        -h|--help) usage; exit 0 ;;
        full|--full) MODE="full" ;;
        920) MODEL="920" ;;
        920b|920B) MODEL="920b" ;;
        920f|920F) MODEL="920f" ;;
        950) MODEL="950" ;;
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
if [ -n "${SDC_DETECT_FUZZ_CMD:-}" ]; then
    FUZZ_CMD=$SDC_DETECT_FUZZ_CMD
else
    FUZZ_CMD="python3 sdc-fuzzing/sdc-fuzzing"
fi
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
    for c in "$SCRIPT_DIR/sdcshield" "$ROOT/builddir/sdcshield" "$ROOT/builddir-gcc/sdcshield"; do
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
REPORT="$OUT/report.txt"
REPORT_IDS="$OUT/report-ids.txt"
cd "$ROOT" || die "无法进入目录 $ROOT"

# ---------------- 型号与能力表 ----------------
FEATURES=${SDC_DETECT_FEATURES:-$(grep -m1 '^Features' /proc/cpuinfo 2>/dev/null | cut -f2)}
has_feat() { case " $FEATURES " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

if [ -z "$MODEL" ]; then
    if has_feat sme; then
        MODEL="920f"; MODEL_REASON="自动识别：Features 含 sme"
    elif has_feat sve2; then
        MODEL="950"; MODEL_REASON="自动识别：Features 含 sve2，不含 sme"
    elif has_feat sve; then
        MODEL="920b"; MODEL_REASON="自动识别：Features 含 sve，不含 sve2、sme"
    else
        MODEL="920"; MODEL_REASON="自动识别：Features 不含 sve、sve2、sme"
    fi
else
    MODEL_REASON="显式指定"
fi

model_caps() {
    case "$1" in
        920) echo "" ;;
        920b) echo "sve" ;;
        920f) echo "sve sve2 sme sme2" ;;
        950) echo "sve sve2" ;;
    esac
}
model_families() {
    case "$1" in
        920) echo "neon eigen" ;;
        920b) echo "sve zlib" ;;
        920f) echo "sve2 sve sme" ;;
        950) echo "sve2 sve zlib" ;;
    esac
}
MODEL_CAPS=$(model_caps "$MODEL")
MODEL_FAMILIES=$(model_families "$MODEL")

requires_supported() {   # requires-tokens caps
    local req=$1 caps=$2 tok
    [ "$req" = "none" ] && return 0
    for tok in ${req//+/ }; do
        case " $caps " in
            *" $tok "*) ;;
            *) return 1 ;;
        esac
    done
    return 0
}

# 型号能力高于本机时给出提示（不改变执行集，执行集以本机可运行性为准）
MODEL_HINTS=()
if [ "$MODEL" = "920f" ] && ! has_feat sme; then
    MODEL_HINTS+=("型号 920f 需要 SME，本机 Features 不含 sme；SME 用例将不可运行")
fi
if { [ "$MODEL" = "950" ] || [ "$MODEL" = "920f" ]; } && ! has_feat sve2; then
    MODEL_HINTS+=("型号 $MODEL 需要 SVE2，本机 Features 不含 sve2；SVE2 用例将不可运行")
fi
if { [ "$MODEL" = "920b" ] || [ "$MODEL" = "950" ] || [ "$MODEL" = "920f" ]; } && ! has_feat sve; then
    MODEL_HINTS+=("型号 $MODEL 需要 SVE，本机 Features 不含 sve；SVE 用例将不可运行")
fi
if [ "$MODEL" = "920" ] && has_feat sve; then
    MODEL_HINTS+=("本机支持 SVE，但 920 模式只跑非 SVE 的 neon/eigen 类别")
fi
for h in ${MODEL_HINTS[@]+"${MODEL_HINTS[@]}"}; do
    echo "提示：$h" >&2
done

# ---------------- 读取源码清单 ----------------
[ -r "$MANIFEST" ] || die "读不到源码清单 $MANIFEST（随包应由打包脚本携带；源码树可运行 python3 scripts/run/gen_sdc_detect_manifest.py 生成）"
declare -A M_FAMILY M_REQUIRES M_MINVL M_QUALITY M_ARCH M_KIND M_COMBOS M_ANY
M_IDS=()
MANIFEST_TOTAL=0
MANIFEST_APPLICABLE=0
MANIFEST_MANUAL=0
case "$(uname -m)" in
    aarch64|arm64) HOST_ARCH=aarch64 ;;
    x86_64|amd64) HOST_ARCH=x86_64 ;;
    *) HOST_ARCH=$(uname -m) ;;
esac

while IFS=$'\t' read -r id family requires minvl quality arch kind combos decls file line || [ -n "${id:-}" ]; do
    id="${id%$'\r'}"
    [ -z "$id" ] && continue
    case "$id" in \#*) continue ;; esac
    MANIFEST_TOTAL=$(( MANIFEST_TOTAL + 1 ))
    M_ANY[$id]=1
    [ "$kind" = manual ] && MANIFEST_MANUAL=$(( MANIFEST_MANUAL + 1 ))
    if [ "$arch" = "$HOST_ARCH" ] || [ "$arch" = "any" ]; then
        MANIFEST_APPLICABLE=$(( MANIFEST_APPLICABLE + 1 ))
        M_IDS+=("$id")
        M_FAMILY[$id]=$family
        M_REQUIRES[$id]=$requires
        M_MINVL[$id]=$minvl
        M_QUALITY[$id]=$quality
        M_ARCH[$id]=$arch
        M_KIND[$id]=$kind
        M_COMBOS[$id]=$combos
    else
        M_KIND[$id]=$kind
        M_ARCH[$id]=$arch
    fi
done < "$MANIFEST"

# ---------------- 读取二进制全量 ----------------
"$BIN" --quality=-1 --list-tests > "$OUT/runnable.txt" 2>/dev/null \
    || die "sdcshield --list-tests 执行失败"
[ -s "$OUT/runnable.txt" ] || die "sdcshield --list-tests 的输出为空"
declare -A RUNNABLE B_IDS B_REQ B_MINVL B_QUALITY
B_ID_LIST=()
while IFS= read -r n; do
    n="${n%$'\r'}"
    [ -n "$n" ] || continue
    RUNNABLE[$n]=1
done < "$OUT/runnable.txt"

ISA_FALLBACK=0
rc=0
"$BIN" --quality=-1 --list-tests-isa > "$OUT/isa.txt" 2>/dev/null || rc=$?
if [ "$rc" -ne 0 ] || [ ! -s "$OUT/isa.txt" ]; then
    ISA_FALLBACK=1
else
    while IFS=$'\t' read -r id req minvl qual; do
        id="${id%$'\r'}"
        [ -n "$id" ] || continue
        B_IDS[$id]=1
        B_ID_LIST+=("$id")
        B_REQ[$id]=${req:-none}
        B_MINVL[$id]=${minvl:-0}
        B_QUALITY[$id]=${qual:-0}
    done < "$OUT/isa.txt"
fi
if [ "$ISA_FALLBACK" = 1 ]; then
    while IFS= read -r n; do
        n="${n%$'\r'}"
        [ -n "$n" ] || continue
        B_IDS[$n]=1
        B_ID_LIST+=("$n")
    done < "$OUT/runnable.txt"
fi

# ---------------- 名单与报告 ----------------
declare -A EMITTED
emit() {   # 级别 用例名 组合号
    local lvl=$1
    if [ "$LIMIT" -gt 0 ] && [ "${EMITTED[$lvl]:-0}" -ge "$LIMIT" ]; then
        return
    fi
    EMITTED[$lvl]=$(( ${EMITTED[$lvl]:-0} + 1 ))
    echo "$1|$2|$3" >> "$LIST"
}

manifest_selectable() {   # id，要求：kind=test、本架构、二进制收录、本机可运行、型号能力支持
    local id=$1
    [ "${M_KIND[$id]:-}" = "test" ] || return 1
    [ -n "${B_IDS[$id]:-}" ] || return 1
    [ -n "${RUNNABLE[$id]:-}" ] || return 1
    requires_supported "${M_REQUIRES[$id]:-none}" "$MODEL_CAPS" || return 1
    return 0
}

MODEL_SUPPORT_COUNT=0
RUNNABLE_COUNT=0
for id in ${M_IDS[@]+"${M_IDS[@]}"}; do
    [ "${M_KIND[$id]:-}" = "test" ] || continue
    [ -n "${B_IDS[$id]:-}" ] || continue
    requires_supported "${M_REQUIRES[$id]:-none}" "$MODEL_CAPS" || continue
    MODEL_SUPPORT_COUNT=$(( MODEL_SUPPORT_COUNT + 1 ))
    [ -n "${RUNNABLE[$id]:-}" ] && RUNNABLE_COUNT=$(( RUNNABLE_COUNT + 1 ))
done

SRC_ONLY=()
BIN_ONLY=()
REQ_MISMATCH=()
NON_ARCH=()
for id in $(printf '%s\n' "${!M_ANY[@]}" | sort); do
    if [ -z "${M_ARCH[$id]:-}" ] || { [ "${M_ARCH[$id]}" != "$HOST_ARCH" ] && [ "${M_ARCH[$id]}" != "any" ]; }; then
        [ "${M_KIND[$id]:-}" = "test" ] && NON_ARCH+=("$id")
        continue
    fi
    [ "${M_KIND[$id]:-}" = "test" ] || continue
    if [ -z "${B_IDS[$id]:-}" ]; then
        SRC_ONLY+=("$id")
    elif [ "$ISA_FALLBACK" = 0 ] && [ "${B_REQ[$id]:-none}" != "${M_REQUIRES[$id]:-none}" ]; then
        REQ_MISMATCH+=("$id")
    fi
done
for id in ${B_ID_LIST[@]+"${B_ID_LIST[@]}"}; do
    [ -n "${M_ANY[$id]:-}" ] || BIN_ONLY+=("$id")
done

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
elif [ "$MODE" = "full" ]; then
    for id in ${M_IDS[@]+"${M_IDS[@]}"}; do
        manifest_selectable "$id" || continue
        [ "${M_COMBOS[$id]}" -gt 0 ] && continue
        emit "${M_FAMILY[$id]}" "$id" "-"
    done
    for id in ${M_IDS[@]+"${M_IDS[@]}"}; do
        manifest_selectable "$id" || continue
        local_n=${M_COMBOS[$id]}
        [ "$local_n" -gt 0 ] || continue
        for (( c = 0; c < local_n; c++ )); do
            emit "adaptive" "$id" "$c"
        done
    done
else
    for fam in $MODEL_FAMILIES; do
        for id in ${M_IDS[@]+"${M_IDS[@]}"}; do
            manifest_selectable "$id" || continue
            [ "${M_FAMILY[$id]}" = "$fam" ] || continue
            [ "${M_QUALITY[$id]}" = "-1" ] && continue
            [ "${M_COMBOS[$id]}" -gt 0 ] && continue
            emit "$fam" "$id" "-"
        done
    done
fi
EXEC_COUNT=$(wc -l < "$LIST")

truncate_ids() {
    local n=0 out=""
    for x in "$@"; do
        n=$(( n + 1 ))
        if [ "$n" -le 20 ]; then
            out="$out${out:+ }$x"
        fi
    done
    if [ "$#" -gt 20 ]; then
        out="$out 等共 $# 个"
    fi
    echo "$out"
}

write_report() {
    local src_only_n=${#SRC_ONLY[@]} non_arch_n=${#NON_ARCH[@]} bin_only_n=${#BIN_ONLY[@]} mismatch_n=${#REQ_MISMATCH[@]}
    {
        echo "型号      : $MODEL（$MODEL_REASON）"
        if [ "$MODE" = "full" ]; then
            echo "模式      : 全量（全部类别 + adaptive 组合 + sdc-fuzzing）"
        else
            echo "模式      : 默认（类别 $MODEL_FAMILIES）"
        fi
        for h in ${MODEL_HINTS[@]+"${MODEL_HINTS[@]}"}; do
            echo "提示      : $h"
        done
        echo "清单      : $MANIFEST（源码声明 $MANIFEST_TOTAL，本架构适用 $MANIFEST_APPLICABLE，manual $MANIFEST_MANUAL）"
        if [ "$ISA_FALLBACK" = 1 ]; then
            echo "二进制    : $BIN（不支持 --list-tests-isa，按本机可运行数 ${#B_ID_LIST[@]} 计）"
        else
            echo "二进制    : $BIN（--list-tests-isa 收录 ${#B_ID_LIST[@]}）"
        fi
        if [ "$src_only_n" -gt 0 ]; then
            echo "源码有/二进制无: $(( src_only_n + non_arch_n ))（非本架构 $non_arch_n、未收录 $src_only_n：$(truncate_ids ${SRC_ONLY[@]+"${SRC_ONLY[@]}"})）"
        else
            echo "源码有/二进制无: $(( src_only_n + non_arch_n ))（非本架构 $non_arch_n、未收录 $src_only_n）"
        fi
        if [ "$bin_only_n" -gt 0 ]; then
            echo "二进制有/源码无: $bin_only_n：$(truncate_ids ${BIN_ONLY[@]+"${BIN_ONLY[@]}"})"
        else
            echo "二进制有/源码无: 0"
        fi
        if [ "$mismatch_n" -gt 0 ]; then
            echo "requires 不一致: $mismatch_n：$(truncate_ids ${REQ_MISMATCH[@]+"${REQ_MISMATCH[@]}"})"
        else
            echo "requires 不一致: 0"
        fi
        echo "型号支持/本机可运行/本次执行: $MODEL_SUPPORT_COUNT / $RUNNABLE_COUNT / $EXEC_COUNT"
    } | tee "$REPORT"
    {
        echo "源码有/二进制无:"
        printf '%s\n' ${SRC_ONLY[@]+"${SRC_ONLY[@]}"}
        echo "非本架构:"
        printf '%s\n' ${NON_ARCH[@]+"${NON_ARCH[@]}"}
        echo "二进制有/源码无:"
        printf '%s\n' ${BIN_ONLY[@]+"${BIN_ONLY[@]}"}
        echo "requires 不一致:"
        printf '%s\n' ${REQ_MISMATCH[@]+"${REQ_MISMATCH[@]}"}
        echo "本次执行:"
        awk -F'|' '{ print $2 "\t" $3 "\t" $1 }' "$LIST"
    } > "$REPORT_IDS"
}

write_report

if [ "$DRY" = 1 ]; then
    echo "sdcshield : $BIN"
    echo "将要运行 : $EXEC_COUNT 个用例（每个最多 $WINDOW 秒；报错 $FAILS 次算达标；找到 $QUALIFY 个达标的用例就停止）"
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

fuzz_available() {
    [ -n "${SDC_DETECT_FUZZ_CMD:-}" ] && return 0
    [ -f "$ROOT/sdc-fuzzing/sdc-fuzzing" ]
}

run_fuzzing() {
    if ! fuzz_available; then
        FUZZ_NOTE="；随包环境不含 sdc-fuzzing，已跳过兜底"
        echo "== 随包环境不含 sdc-fuzzing，已跳过兜底"
        echo "sdc-fuzzing|sdc-fuzzing|-|0|0|跳过" >> "$SUMMARY"
        return 0
    fi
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
        [ -n "${RUNNABLE[$n]:-}" ] || continue
        process "sdc-fuzzing" "$n" "-"
        [ "$STOPPED" = 1 ] && return 0
        [ "$INTERRUPTED" = 1 ] && return 0
    done
    return 0
}

echo "sdcshield : $BIN"
echo "名单      : $EXEC_COUNT 个用例（$LIST）"
echo "规则      : 每个用例最多 $WINDOW 秒；报错 $FAILS 次算达标；找到 $QUALIFY 个达标的用例就停止"
echo "结果目录  : $OUT"
echo "# 级别|用例名|组合号|报错次数|用时秒数|结论" > "$SUMMARY"

while IFS='|' read -r lvl name combo; do
    process "$lvl" "$name" "$combo"
    [ "$STOPPED" = 1 ] && break
    [ "$INTERRUPTED" = 1 ] && break
done < "$LIST"

FUZZ_NOTE=""
if [ "$MODE" = "full" ] && [ "$INTERRUPTED" != 1 ] && [ "$STOPPED" != 1 ] && [ "$SKIP_FUZZING" != 1 ]; then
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
