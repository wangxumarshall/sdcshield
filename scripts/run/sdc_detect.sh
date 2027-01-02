#!/bin/bash
# sdc_detect.sh — 按芯片型号一键 SDC 离线检测（客户入口）
#
# 运行输出和帮助均为英文；注释保留中文。
#
# 用法：
#   sdc_detect.sh <920|920b|920f|950|auto> [full] [--dry-run] [--smoke] [--once] [透传参数…]
#   sdc_detect.sh                      # 不带任何参数：打印英文帮助（全部参数和用法）
#   sdc_detect.sh auto                 # 按 /proc/cpuinfo Features 自动识别型号
#   sdc_detect.sh 920                  # 920 默认：NEON + eigen 类用例
#   sdc_detect.sh 920b                 # 920b 默认：SVE + zlib（zlib/zstd/zfuzz）类用例
#   sdc_detect.sh 920f                 # 920f 默认：SVE2 + SVE + SME 类用例
#   sdc_detect.sh 950                  # 950 默认：SVE2 + SVE + zlib 类用例
#   sdc_detect.sh <型号> full          # 该型号支持的全部编译用例 + adaptive 组合 + sdc-fuzzing
#   sdc_detect.sh <型号> --dry-run     # 只打印清单/报告和将要运行的用例，不运行
#   sdc_detect.sh <型号> --smoke       # 快速自检（每个类别最多 2 个用例，每个 3 秒，全局阈值 2 次，
#                                      #   跳过 sdc-fuzzing）；同样循环，只跑一遍要再加 --once
#   sdc_detect.sh <型号> --once        # 名单只走一遍，计数规则与默认相同（等同于轮数上限 1，
#                                      #   优先于 SDC_DETECT_MAX_ROUNDS）
#   sdc_detect.sh -h|--help            # 打印英文帮助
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
# 带参数但省略型号（或写 auto）时自动识别；显式型号参数优先于自动识别。
# 完全不传参数时不运行检测，只打印帮助。
#
# 停止规则（所有模式相同）：
#   按名单顺序跑完一遍算一轮。没有达到停止条件就一轮接一轮循环，默认不限轮数。
#   每个用例最多运行 SDC_DETECT_WINDOW 秒（默认 300 秒）。用例一报错，这次运行就结束，记 1 次报错，
#   然后立刻重新运行它，直到它不再报错或时间窗用完，再按名单前进。
#   每次报错（fail/crash）都计入同一个全局累计，跨用例、跨轮次相加；skip 和 incomplete 不计。
#   全局累计达到 SDC_DETECT_FAILS 次（默认 5 次）时整个流程立刻停止，已产生的文件全部保留。
#   达到 SDC_DETECT_MAX_ROUNDS 轮（默认 0 = 不限）仍未检出时正常收尾。
#   一轮跑完没有任何一个用例得出结论（全是 skipped 或 incomplete）时按准备失败退出（退出码 1），不再开
#   下一轮；原因看本轮目录里的第一个 console 文件。
#   旧的"单用例 300 秒内报错 10 次算达标、凑够 5 个达标用例才停"的判据已经废弃：SDC_DETECT_QUALIFY
#   仍可以设置但被忽略，没有任何参数能恢复旧判据。
#   full 模式在第 1 轮末尾运行一次 sdc-fuzzing（--no-detect）生成用例：生成且本机可运行的用例立即
#   运行一遍，并以 sdc-fuzzing 级别追加进名单参加后续轮次。生成失败只在结果行记一句备注，不计入
#   报错；随包环境没有 sdc-fuzzing 时自动跳过并说明。
#
# 可以用环境变量调整的参数：
#   SDC_DETECT_WINDOW        每个用例最长运行的秒数（默认 300）
#   SDC_DETECT_FAILS         全局累计报错多少次就停止整个流程（默认 5）
#   SDC_DETECT_MAX_ROUNDS    轮数上限，0 表示无限循环（默认 0）；--once 等同于 1，并优先于此变量
#   SDC_DETECT_QUALIFY       已废弃、被忽略（旧"单用例达标"规则用，保留只为旧命令行不报错）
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
# 结果：结果目录里每轮一个子目录 round-NNNN/，这一轮的 yaml 和 console 都在里面；顶层的 summary.txt
#       跨轮累计追加。第一行是列名 round|level|test|combo|fails|seconds|verdict|total，之后每个用例
#       每轮一行：轮次|级别|用例名|组合号|本窗口报错次数|用时秒数|结论|写入这一行时的全局累计。
#       结论（verdict）是 failed（本窗口有报错，已计入全局累计）、no-error（无报错）、skipped（跳过）、
#       incomplete（未完成）之一。自定义名单的级别是 custom，sdc-fuzzing 生成的用例是 sdc-fuzzing。
#       最后一行是 result|<说明>，共三种：
#         result|SDC detected: <N> failures in <R> rounds (last: <用例> round <r>)   全局累计达到阈值
#         result|no SDC in <R> rounds (fails_total=<K>)                            --once 或轮数上限走完
#         result|interrupted (fails_total=<K>, rounds=<R>)                         被 Ctrl-C 中断
#       no SDC 只表示全局累计没有达到阈值：fails_total 可能大于 0，退出码 0 不代表没有报错，要看 FAIL # 行和 total 列。
#       full 模式下 no SDC 结果行后面可能带一句 "; sdc-fuzzing …" 的备注（运行过、失败或随包没有）。
#       每轮开始时在控制台打印 == round <N> start <时间戳> (fails_total=<K>)。脚本本身不计算
#       time-to-fail，事后计算时以这个时间戳为参考点。
#       报告写入 report.txt（英文标签 Model/Mode/Manifest/Binary/Source-only/Binary-only/
#       Requires-mismatch 等），差集完整列表写入 report-ids.txt。
#       长期驻留时结果目录随轮数持续增长（每轮每个用例都有 yaml 和 console），需要自己留意磁盘占用。
# 退出码：0 全局累计达到阈值而停止，或 --once / SDC_DETECT_MAX_ROUNDS 走完正常收尾；1 准备失败（含某一轮
#       没有任何用例得出结论）；2 被 Ctrl-C 中断（已有结果保留）。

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

# 英文帮助独立成文（头注释保留中文，不再从注释抽取）
usage() {
    cat <<'EOF'
sdc_detect.sh - one-click offline SDC detection by chip model (customer entry)

Usage:
  sdc_detect.sh <920|920b|920f|950|auto> [full] [--dry-run] [--smoke] [--once] [extra args...]
  sdc_detect.sh                        # no arguments: print this help
  sdc_detect.sh auto                   # auto-detect model from /proc/cpuinfo Features
  sdc_detect.sh 920                    # 920 default: NEON + eigen test families
  sdc_detect.sh 920b                   # 920b default: SVE + zlib (zlib/zstd/zfuzz) families
  sdc_detect.sh 920f                   # 920f default: SVE2 + SVE + SME families
  sdc_detect.sh 950                    # 950 default: SVE2 + SVE + zlib families
  sdc_detect.sh <model> full           # all compiled tests for the model + adaptive combos + sdc-fuzzing
  sdc_detect.sh <model> --dry-run      # print the report and the tests that would run, without running
  sdc_detect.sh <model> --smoke        # quick self-check (max 2 tests per family, 3 seconds each, global
                                       # threshold 2, no sdc-fuzzing); it still loops, add --once for one pass
  sdc_detect.sh <model> --once         # run the list once and exit; counting is the same as the default
                                       # (same as SDC_DETECT_MAX_ROUNDS=1, wins over that variable)
  sdc_detect.sh -h|--help              # print this help
  SDC_BIN=<path> sdc_detect.sh ...     # use a specific sdcshield binary
  Remaining arguments are passed through to sdcshield (e.g. --cpuset 0-47).

Model auto-detection (model omitted or 'auto'): Features contains sme -> 920f,
else sve2 -> 950, else sve -> 920b, else 920. An explicit model wins.

Test sources are reported separately: the source manifest
(sdc_detect_manifest.tsv, generated by scripts/run/gen_sdc_detect_manifest.py)
and the binary list (sdcshield --list-tests-isa). The execution set is their
intersection filtered by model capabilities and family; a test must also
appear in --list-tests to actually run.

Stop rules (identical in every mode): the list is run in order; one pass
over the list is a round. Unless a stop condition is reached, rounds repeat
without limit (SDC_DETECT_MAX_ROUNDS=0). Each test runs at most
SDC_DETECT_WINDOW seconds (default 300). On the first failure the run ends,
counts as 1 failure, and the test is rerun immediately until it no longer
fails or its window is used up. Every failure (fail or crash) adds to one
global counter across all tests and rounds; skip and incomplete runs do not
count. The whole flow stops as soon as that counter reaches SDC_DETECT_FAILS
(default 5) and keeps every file produced so far.
The former rule ("10 failures within one test's window qualify the test, 5
qualifying tests stop the flow") is retired: SDC_DETECT_QUALIFY is still
accepted but ignored, and no setting restores the old rule.
In full mode sdc-fuzzing runs once at the end of round 1 (sdc-fuzzing
--no-detect). Generated tests that can run on this host run once right away
and join the list for the following rounds. A generation failure only adds
a note to the result line and is not counted; packaged environments without
sdc-fuzzing skip it with a note.
If a round finishes without a single conclusive test result (every window
skipped or incomplete), the flow stops with exit code 1 instead of starting
another round; look at the first .console file in that round's directory
for the cause.

Environment variables:
  SDC_DETECT_WINDOW        max seconds per test (default 300)
  SDC_DETECT_FAILS         global failures that stop the whole flow (default 5)
  SDC_DETECT_MAX_ROUNDS    round limit, 0 = loop without limit (default 0); --once means 1 and wins
  SDC_DETECT_QUALIFY       deprecated and ignored (former per-test qualification rule)
  SDC_DETECT_LIMIT         max tests per family, 0 = unlimited (default 0)
  SDC_DETECT_OUT           output directory (default ./sdc-detect-<timestamp>)
  SDC_DETECT_MANIFEST      source manifest path (default: tsv next to the script or in scripts/run/)
  SDC_DETECT_LIST_FILE     custom list file, one test per line, optionally name#combo;
                           skips model/family filtering but not runnability checks
  SDC_DETECT_EXTRA_ARGS    extra arguments passed to sdcshield
  SDC_DETECT_SKIP_FUZZING  set to 1 to skip sdc-fuzzing
  SDC_DETECT_FUZZ_CMD      command to run sdc-fuzzing (default: python3 sdc-fuzzing/sdc-fuzzing)
  SDC_DETECT_FEATURES      override the /proc/cpuinfo Features line (for selftest)
  SDC_BIN                  path to the sdcshield binary

Output: the output directory holds one round-NNNN/ subdirectory per round with
the yaml and console files of that round, the files report.txt and
report-ids.txt, and the top-level summary.txt, which is appended across
rounds. Its first line is the column header, then one line per test per round:
  round|level|test|combo|fails|seconds|verdict|total
fails = failures in this test's window, total = global counter when the line
was written. Verdict is one of: failed (this window had failures, already
counted), no-error, skipped, incomplete. The last line is one of:
  result|SDC detected: <N> failures in <R> rounds (last: <test> round <r>)
  result|no SDC in <R> rounds (fails_total=<K>)
  result|interrupted (fails_total=<K>, rounds=<R>)
In full mode the "no SDC" line may carry a "; sdc-fuzzing ..." note (ran,
failed, or not present in the package). "no SDC" only means the global
threshold was not reached: fails_total may be greater than 0 and exit code 0
does not mean zero failures; check the FAIL # console lines and the total
column. Every round start is announced on the console by a line of the form
"== round <N> start <timestamp> (fails_total=<K>)". The script does not compute
time-to-fail itself; use that timestamp as the reference point. The report is
written to report.txt and the full difference lists to report-ids.txt. The
output directory grows with every round (yaml and console files per test),
so watch its disk usage during long residency.

Exit codes: 0 stopped at the global failure threshold, or finished normally
(--once or SDC_DETECT_MAX_ROUNDS reached); 1 setup failure, or a round that
ended without any conclusive test result; 2 interrupted by Ctrl-C (the results
so far are kept).
EOF
}

die() {
    echo "FATAL: $*" >&2
    exit 1
}

# 不带任何参数：打印帮助，不运行检测
if [ "$#" -eq 0 ]; then
    usage
    exit 0
fi

MODEL=""
MODE="default"
SMOKE=0
DRY=0
ONCE=0
PASSTHROUGH=()
for a in "$@"; do
    case "$a" in
        --smoke) SMOKE=1 ;;
        --dry-run) DRY=1 ;;
        --once) ONCE=1 ;;
        -h|--help) usage; exit 0 ;;
        full|--full) MODE="full" ;;
        auto) MODEL="" ;;
        920) MODEL="920" ;;
        920b|920B) MODEL="920b" ;;
        920f|920F) MODEL="920f" ;;
        950) MODEL="950" ;;
        *) PASSTHROUGH+=("$a") ;;
    esac
done

if [ "$SMOKE" = 1 ]; then
    : "${SDC_DETECT_WINDOW:=3}" "${SDC_DETECT_FAILS:=2}"
    : "${SDC_DETECT_LIMIT:=2}" "${SDC_DETECT_SKIP_FUZZING:=1}"
fi
WINDOW=${SDC_DETECT_WINDOW:-300}
# FAILS 是全局累计阈值：所有用例的每次报错都累加，达到这么多次就停止整个流程。
# SDC_DETECT_QUALIFY 仍可设置但已忽略（旧的"单用例达标"语义已废弃）。
FAILS=${SDC_DETECT_FAILS:-5}
LIMIT=${SDC_DETECT_LIMIT:-0}
# MAX_ROUNDS 是轮数上限：0 表示一轮接一轮无限循环，直到累计报错达到 FAILS 或被 Ctrl-C 打断。
# --once 与默认的计数口径完全相同，唯一区别是名单只走一遍，所以实现上就是上限 1，优先于环境变量。
MAX_ROUNDS=${SDC_DETECT_MAX_ROUNDS:-0}
SKIP_FUZZING=${SDC_DETECT_SKIP_FUZZING:-}
if [ -n "${SDC_DETECT_FUZZ_CMD:-}" ]; then
    FUZZ_CMD=$SDC_DETECT_FUZZ_CMD
else
    FUZZ_CMD="python3 sdc-fuzzing/sdc-fuzzing"
fi
for v in WINDOW FAILS LIMIT MAX_ROUNDS; do
    [[ "${!v}" =~ ^[0-9]+$ ]] || die "WINDOW, FAILS, LIMIT and MAX_ROUNDS must be non-negative integers"
done
[ "$WINDOW" -ge 1 ] && [ "$FAILS" -ge 1 ] || die "WINDOW and FAILS must each be at least 1"
# 先校验环境变量再应用 --once：--once 不应让非法的 MAX_ROUNDS 蒙混过关
if [ "$ONCE" = 1 ]; then
    MAX_ROUNDS=1
fi
# 控制台上描述轮数上限的一句话（dry-run 的 Will run 行和正式运行的 Rules 行共用）
rounds_desc() {
    if [ "$MAX_ROUNDS" -gt 0 ]; then
        echo "at most $MAX_ROUNDS round$([ "$MAX_ROUNDS" -eq 1 ] || echo s)"
    else
        echo "unlimited (loops until the global threshold or Ctrl-C)"
    fi
}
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
    || die "cannot find a runnable sdcshield binary; build it first (see README \"Building from source\") or set SDC_BIN=<path>"

# ---------------- 结果目录 ----------------
OUT=${SDC_DETECT_OUT:-"$PWD/sdc-detect-$(date +%Y%m%d-%H%M%S)"}
mkdir -p "$OUT" || die "cannot create output directory $OUT"
SUMMARY="$OUT/summary.txt"
LIST="$OUT/list.txt"
REPORT="$OUT/report.txt"
REPORT_IDS="$OUT/report-ids.txt"
cd "$ROOT" || die "cannot enter directory $ROOT"

# ---------------- 型号与能力表 ----------------
FEATURES=${SDC_DETECT_FEATURES:-$(grep -m1 '^Features' /proc/cpuinfo 2>/dev/null | cut -f2)}
has_feat() { case " $FEATURES " in *" $1 "*) return 0 ;; *) return 1 ;; esac; }

if [ -z "$MODEL" ]; then
    if has_feat sme; then
        MODEL="920f"; MODEL_REASON="auto-detected: Features contain sme"
    elif has_feat sve2; then
        MODEL="950"; MODEL_REASON="auto-detected: Features contain sve2, no sme"
    elif has_feat sve; then
        MODEL="920b"; MODEL_REASON="auto-detected: Features contain sve, no sve2/sme"
    else
        MODEL="920"; MODEL_REASON="auto-detected: Features lack sve/sve2/sme"
    fi
else
    MODEL_REASON="explicitly specified"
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
    MODEL_HINTS+=("model 920f requires SME but host Features lack sme; SME tests will not run")
fi
if { [ "$MODEL" = "950" ] || [ "$MODEL" = "920f" ]; } && ! has_feat sve2; then
    MODEL_HINTS+=("model $MODEL requires SVE2 but host Features lack sve2; SVE2 tests will not run")
fi
if { [ "$MODEL" = "920b" ] || [ "$MODEL" = "950" ] || [ "$MODEL" = "920f" ]; } && ! has_feat sve; then
    MODEL_HINTS+=("model $MODEL requires SVE but host Features lack sve; SVE tests will not run")
fi
if [ "$MODEL" = "920" ] && has_feat sve; then
    MODEL_HINTS+=("host supports SVE but 920 mode only runs the non-SVE neon/eigen families")
fi
for h in ${MODEL_HINTS[@]+"${MODEL_HINTS[@]}"}; do
    echo "Hint: $h" >&2
done

# ---------------- 读取源码清单 ----------------
[ -r "$MANIFEST" ] || die "cannot read source manifest $MANIFEST (packages should ship it; in a source tree run python3 scripts/run/gen_sdc_detect_manifest.py)"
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
    || die "sdcshield --list-tests failed"
[ -s "$OUT/runnable.txt" ] || die "sdcshield --list-tests output is empty"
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
    [ -r "$SDC_DETECT_LIST_FILE" ] || die "cannot read list file $SDC_DETECT_LIST_FILE"
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%$'\r'}"
        line="${line#"${line%%[![:space:]]*}"}"
        [ -z "$line" ] && continue
        case "$line" in \#*) continue ;; esac
        name=${line%%#*}
        combo="-"
        if [[ "$line" == *"#"* ]]; then combo=${line#*#}; fi
        [[ "$name" =~ ^[A-Za-z0-9_]+$ ]] || die "unrecognized line in list file: $line"
        [[ "$combo" == "-" || "$combo" =~ ^[0-9]+$ ]] || die "combo number in list file is not numeric: $line"
        emit "custom" "$name" "$combo"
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
        out="$out ... ($# total)"
    fi
    echo "$out"
}

write_report() {
    local src_only_n=${#SRC_ONLY[@]} non_arch_n=${#NON_ARCH[@]} bin_only_n=${#BIN_ONLY[@]} mismatch_n=${#REQ_MISMATCH[@]}
    {
        echo "Model     : $MODEL ($MODEL_REASON)"
        if [ "$MODE" = "full" ]; then
            echo "Mode      : full (all families + adaptive combos + sdc-fuzzing)"
        else
            echo "Mode      : default (families: $MODEL_FAMILIES)"
        fi
        for h in ${MODEL_HINTS[@]+"${MODEL_HINTS[@]}"}; do
            echo "Hint      : $h"
        done
        echo "Manifest  : $MANIFEST (source declarations: $MANIFEST_TOTAL, applicable to this arch: $MANIFEST_APPLICABLE, manual: $MANIFEST_MANUAL)"
        if [ "$ISA_FALLBACK" = 1 ]; then
            echo "Binary    : $BIN (--list-tests-isa unsupported; counting ${#B_ID_LIST[@]} runnable tests)"
        else
            echo "Binary    : $BIN (--list-tests-isa lists ${#B_ID_LIST[@]} tests)"
        fi
        if [ "$src_only_n" -gt 0 ]; then
            echo "Source-only: $(( src_only_n + non_arch_n )) (other-arch $non_arch_n, not-compiled $src_only_n: $(truncate_ids ${SRC_ONLY[@]+"${SRC_ONLY[@]}"}))"
        else
            echo "Source-only: $(( src_only_n + non_arch_n )) (other-arch $non_arch_n, not-compiled $src_only_n)"
        fi
        if [ "$bin_only_n" -gt 0 ]; then
            echo "Binary-only: $bin_only_n: $(truncate_ids ${BIN_ONLY[@]+"${BIN_ONLY[@]}"})"
        else
            echo "Binary-only: 0"
        fi
        if [ "$mismatch_n" -gt 0 ]; then
            echo "Requires-mismatch: $mismatch_n: $(truncate_ids ${REQ_MISMATCH[@]+"${REQ_MISMATCH[@]}"})"
        else
            echo "Requires-mismatch: 0"
        fi
        echo "Model-supported / runnable / selected: $MODEL_SUPPORT_COUNT / $RUNNABLE_COUNT / $EXEC_COUNT"
    } | tee "$REPORT"
    {
        echo "source-only:"
        for id in ${SRC_ONLY[@]+"${SRC_ONLY[@]}"}; do echo "$id"; done
        echo "other-arch:"
        for id in ${NON_ARCH[@]+"${NON_ARCH[@]}"}; do echo "$id"; done
        echo "binary-only:"
        for id in ${BIN_ONLY[@]+"${BIN_ONLY[@]}"}; do echo "$id"; done
        echo "requires-mismatch:"
        for id in ${REQ_MISMATCH[@]+"${REQ_MISMATCH[@]}"}; do echo "$id"; done
        echo "selected:"
        awk -F'|' '{ print $2 "\t" $3 "\t" $1 }' "$LIST"
    } > "$REPORT_IDS"
}

write_report

# 名单里没有任何可运行的用例时按准备失败退出，不能当作"跑完未检出"正常结束；--dry-run 仍照常打印
[ "$EXEC_COUNT" -gt 0 ] || [ "$DRY" = 1 ] || die "execution list is empty (no runnable tests selected)"

if [ "$DRY" = 1 ]; then
    echo "sdcshield : $BIN"
    echo "Will run  : $EXEC_COUNT tests (max $WINDOW s each; stop after $FAILS total failures; rounds: $(rounds_desc))"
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
    # 收到 Ctrl-C 之后不再启动新的子进程。轮与轮之间、sdc-fuzzing 与生成用例之间这些没有阻塞等待的
    # 间隙里，信号可能在上一次 INTERRUPTED 检查之后到达；130 = 128 + SIGINT，调用方按未完成处理。
    [ "$INTERRUPTED" = 1 ] && return 130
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

# FAILS_TOTAL 是全局累计报错次数：每个用例的每次 fail/crash 都加 1，达到 FAILS 就停止（STOPPED=1）。
# ROUND 是当前轮次号（主循环每轮加 1），LAST_FAIL_TEST/LAST_FAIL_ROUND 记录最近一次报错的位置。
# IDX 是用例在本轮内的序号，只用于 yaml 文件名，每轮开头在主循环里重置。
FAILS_TOTAL=0
STOPPED=0
ROUND=0
LAST_FAIL_TEST=""
LAST_FAIL_ROUND=1
# CONCLUSIVE 是本轮得出结论的窗口数（verdict 为 no-error 或 failed），每轮开头清零：一轮跑完仍是 0，说明
# 名单里的用例全是 skipped / incomplete，再循环也只是空转，主循环据此按准备失败退出。
CONCLUSIVE=0

# 运行一个用例的时间窗，向 summary.txt 写一行。每次 fail/crash 都计入全局累计 FAILS_TOTAL 并立刻
# 打印一行，累计达到 FAILS 时置 STOPPED=1 并停止重跑。返回 0 表示未达阈值、流程可以继续。
# yaml 和 console 写在当前轮目录 RDIR 下，文件名前缀是本用例在本轮内的序号。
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
        yaml="$RDIR/$(printf '%03d' "$IDX")_${name}${suffix}.$k.yaml"
        rc=0
        run_child env ${envv[@]+"${envv[@]}"} timeout -s INT "$(( left + 30 ))" "$BIN" \
            --quality=-1 -e "$name" -t "$(( left * 1000 ))" -Y -o "$yaml" \
            ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"} ${PASSTHROUGH[@]+"${PASSTHROUGH[@]}"} \
            > "$yaml.console" 2>&1 || rc=$?
        r=$(classify_run "$yaml" "$rc")
        case "$r" in
            fail)
                fails=$(( fails + 1 ))
                FAILS_TOTAL=$(( FAILS_TOTAL + 1 ))
                LAST_FAIL_TEST=$name
                LAST_FAIL_ROUND=$ROUND
                echo "FAIL #$FAILS_TOTAL round=$ROUND test=$name combo=$combo yaml=$yaml"
                if [ "$FAILS_TOTAL" -ge "$FAILS" ]; then
                    verdict="failed"
                    STOPPED=1
                    break
                fi ;;
            pass)
                if [ "$fails" -gt 0 ]; then verdict="failed"; else verdict="no-error"; fi
                break ;;
            skip) verdict="skipped"; break ;;
            *)    incomplete=1; break ;;
        esac
        [ "$INTERRUPTED" = 1 ] && break
    done
    if [ -z "$verdict" ]; then
        if [ "$INTERRUPTED" = 1 ] || [ "$incomplete" = 1 ]; then
            verdict="incomplete"
        elif [ "$fails" -gt 0 ]; then
            verdict="failed"
        else
            verdict="no-error"
        fi
    fi
    case "$verdict" in no-error|failed) CONCLUSIVE=$(( CONCLUSIVE + 1 )) ;; esac
    # 列：轮次|级别|用例名|组合号|本窗口报错次数|用时秒数|结论|写入时的全局累计
    local line="$ROUND|$lvl|$name|$combo|$fails|$(( SECONDS - start ))|$verdict|$FAILS_TOTAL"
    echo "$line" >> "$SUMMARY"
    echo "  $line"
    [ "$STOPPED" != 1 ]
}

process() {   # 级别 用例名 组合号；返回值同 run_window（0 = 未达全局阈值）
    IDX=$(( IDX + 1 ))
    run_window "$@"
}

fuzz_available() {
    [ -n "${SDC_DETECT_FUZZ_CMD:-}" ] && return 0
    [ -f "$ROOT/sdc-fuzzing/sdc-fuzzing" ]
}

run_fuzzing() {
    # 只在第 1 轮末尾由主循环调用一次。生成成功后，本机可运行的生成用例以 sdc-fuzzing 级别追加进
    # list.txt（后续轮次重读名单时自然包含它们），并在这里立即运行一遍，所以 --once 也有 fuzzing 兜底。
    # 生成失败或随包没有 sdc-fuzzing 时只记 FUZZ_NOTE（没有 sdc-fuzzing 时另写一行 skipped），
    # 都不计入 FAILS_TOTAL。
    if ! fuzz_available; then
        FUZZ_NOTE="; sdc-fuzzing not present in package, fallback skipped"
        echo "== sdc-fuzzing not present in package, fallback skipped"
        echo "$ROUND|sdc-fuzzing|sdc-fuzzing|-|0|0|skipped|$FAILS_TOTAL" >> "$SUMMARY"
        return 0
    fi
    echo "== running sdc-fuzzing: $FUZZ_CMD"
    local rc=0 gen n emitted_before added=0
    # 加 --no-detect：sdc-fuzzing 自带的检出测试每个用例最多要 5 分钟；这里生成的用例由本脚本
    # 按同样的时间窗规则运行（见下面的 process），不重复做一遍
    run_child bash -c "$FUZZ_CMD --no-detect" || rc=$?
    if [ "$rc" -ne 0 ]; then
        FUZZ_NOTE="; sdc-fuzzing failed (exit code $rc)"
        echo "  sdc-fuzzing failed, exit code $rc"
        return 0
    fi
    FUZZ_NOTE="; sdc-fuzzing ran"
    gen=$(grep -hoE 'DECLARE_TEST\(sdc_fuzzing_[a-z0-9_]+' "$ROOT"/tests/cpu/sdc_fuzzing/*.cpp 2>/dev/null \
          | sed 's/DECLARE_TEST(//' | awk '!seen[$0]++')
    for n in $gen; do
        [ -n "${RUNNABLE[$n]:-}" ] || continue
        # emit 受每级别上限 LIMIT 约束。没被追加进名单的生成用例也不在这里运行，这样第 1 轮末尾
        # 运行的生成用例和后续轮次重读名单得到的完全一致。
        emitted_before=${EMITTED[sdc-fuzzing]:-0}
        emit "sdc-fuzzing" "$n" "-"
        [ "${EMITTED[sdc-fuzzing]:-0}" -gt "$emitted_before" ] || continue
        added=$(( added + 1 ))
        process "sdc-fuzzing" "$n" "-"
        [ "$STOPPED" = 1 ] && return 0
        [ "$INTERRUPTED" = 1 ] && return 0
    done
    echo "== sdc-fuzzing: $added generated test(s) appended to the list as level sdc-fuzzing"
    return 0
}

# full 模式下第 1 轮末尾生成的 sdc-fuzzing 用例会追加进名单，所以控制台上的用例数只是开跑时的快照
LIST_NOTE=""
if [ "$MODE" = "full" ] && [ "$SKIP_FUZZING" != 1 ] && fuzz_available; then
    LIST_NOTE="; sdc-fuzzing generated tests join the list after round 1 if generation succeeds"
fi
echo "sdcshield : $BIN"
echo "List      : $EXEC_COUNT tests ($LIST)$LIST_NOTE"
echo "Rules     : max $WINDOW s per test; stop after $FAILS total failures; rounds: $(rounds_desc)"
echo "Output dir: $OUT"
echo "# round|level|test|combo|fails|seconds|verdict|total" > "$SUMMARY"

# 主循环：一轮接一轮按 list.txt 的顺序运行，直到累计报错达到 FAILS（STOPPED=1）、被 Ctrl-C 打断
# （INTERRUPTED=1）或达到轮数上限 MAX_ROUNDS（0 表示不限）。每轮一个独立子目录 round-NNNN/，
# yaml 和 console 都落在里面；每轮开始打印轮次号、起点时间和当时的全局累计。脚本本身不计算
# time-to-fail，这个起点时间戳是消费方计算 ttf 的参考点。每轮重新读取 list.txt，所以 full 模式
# 第 1 轮末尾由 run_fuzzing 追加的生成用例从第 2 轮起自然在名单里；sdc-fuzzing 只在第 1 轮末尾
# 运行一次。
FUZZ_NOTE=""
while :; do
    # 名单文件缺失或被清空时按准备失败退出：否则每轮一个用例都不跑，会无限空转
    [ -s "$LIST" ] || die "list file $LIST is empty or missing"
    ROUND=$(( ROUND + 1 ))
    IDX=0   # 每轮从 1 重新编号（process 先加 1 再用），同一用例在两轮里的 yaml 文件名相同
    CONCLUSIVE=0
    # 轮目录固定 4 位：轮数过千后仍按字典序排列（横幅和结果行里的轮次号不补零）
    RDIR="$OUT/round-$(printf '%04d' "$ROUND")"
    mkdir -p "$RDIR" || die "cannot create round directory $RDIR"
    echo "== round $ROUND start $(date +%Y-%m-%dT%H:%M:%S%z) (fails_total=$FAILS_TOTAL)"
    while IFS='|' read -r lvl name combo; do
        # Ctrl-C 落在上一行之后、这里之前时不再开新窗口：否则会多出一行 incomplete 和一对空的 yaml/console。
        # run_child 对 INTERRUPTED 已有早退，这里补上调用方这一侧。
        [ "$INTERRUPTED" = 1 ] && break
        process "$lvl" "$name" "$combo"
        [ "$STOPPED" = 1 ] && break
        [ "$INTERRUPTED" = 1 ] && break
    done < "$LIST"
    if [ "$MODE" = "full" ] && [ "$ROUND" -eq 1 ] && [ "$INTERRUPTED" != 1 ] && [ "$STOPPED" != 1 ] && [ "$SKIP_FUZZING" != 1 ]; then
        run_fuzzing
    fi
    [ "$STOPPED" = 1 ] && break
    [ "$INTERRUPTED" = 1 ] && break
    # 一轮跑完没有任何窗口得出结论（全是 skipped / incomplete）时按准备失败退出：继续循环只会一轮轮空转，
    # 最后报出误导性的 "no SDC"。中断和达标的轮次已在上面跳出，不受此检查影响。
    [ "$CONCLUSIVE" -gt 0 ] || die "no conclusive test results in round $ROUND (all skipped/incomplete); check the first .console file in $RDIR"
    [ "$MAX_ROUNDS" -gt 0 ] && [ "$ROUND" -ge "$MAX_ROUNDS" ] && break
done

if [ "$INTERRUPTED" = 1 ]; then
    FINAL="interrupted (fails_total=$FAILS_TOTAL, rounds=$ROUND)"
    RC=2
elif [ "$STOPPED" = 1 ]; then
    FINAL="SDC detected: $FAILS failures in $ROUND rounds (last: $LAST_FAIL_TEST round $LAST_FAIL_ROUND)"
    RC=0
else
    FINAL="no SDC in $ROUND rounds (fails_total=$FAILS_TOTAL)$FUZZ_NOTE"
    RC=0
fi
echo "result|$FINAL" >> "$SUMMARY"
echo "Result: $FINAL"
echo "Summary file: $SUMMARY"
exit "$RC"
