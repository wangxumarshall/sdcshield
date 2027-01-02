#!/bin/bash
# sdc_detect_selftest.sh — sdc_detect.sh 的自检
#
# 用一个假的 sdcshield 程序和一份夹具清单代替真实二进制，检查型号选择、类别过滤、
# 源码/二进制双来源报告、回退路径、停止规则、Ctrl-C、adaptive 组合、sdc-fuzzing（只在第 1 轮末尾
# 生成一次，生成的用例并入名单参加后续轮次），以及轮次循环（跨轮累计、轮目录、--once、
# SDC_DETECT_MAX_ROUNDS、每轮开头的名单守卫、整轮无结论时退出）。
# 全部用例在本机大约半分钟跑完（其中几项要等真实的 Ctrl-C 和超时路径），不需要真的 sdcshield。
# 仓库只在运行期间临时多出 tests/cpu/sdc_fuzzing/ 下的生成用例桩文件，退出时删除。
#
# 用法：bash scripts/run/sdc_detect_selftest.sh
# 退出码：0 全部通过；1 有失败的用例。

set -uo pipefail
# 自检不受父进程环境里同名旋钮的影响：这些变量由各用例按需显式注入，没注入的一律取脚本默认值。
# SDC_DETECT_WINDOW 也在其中：t_smoke_loops 验证的是 --smoke 自己注入的 3 秒窗口。
# 直接调用脚本（不经 run_detect）的用例不会逐个设置这些变量，所以这里把全部 SDC_DETECT_* 旋钮
# 和 SDC_BIN 一起清掉，父环境里的名单文件、结果目录或清单路径都不会漏进来。
unset SDC_DETECT_FAILS SDC_DETECT_QUALIFY SDC_DETECT_MAX_ROUNDS SDC_DETECT_WINDOW \
    SDC_DETECT_LIST_FILE SDC_DETECT_OUT SDC_DETECT_MANIFEST SDC_DETECT_LIMIT \
    SDC_DETECT_EXTRA_ARGS SDC_DETECT_SKIP_FUZZING SDC_DETECT_FUZZ_CMD SDC_DETECT_FEATURES SDC_BIN

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DETECT="$SCRIPT_DIR/sdc_detect.sh"
ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/sdc-detect-selftest.XXXXXX")
# 生成用例的桩文件写在仓库的 tests/cpu/sdc_fuzzing/ 下（run_fuzzing 的扫描目录）：用例中途失败时也要删掉
trap 'rm -f "$ROOT"/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub*.cpp; rmdir "$ROOT"/tests/cpu/sdc_fuzzing 2>/dev/null; rm -rf "$TMP"' EXIT

PASS=0
FAILED=0

# 假的 sdcshield：行为由环境变量 STUB_LOG、STUB_LIST、STUB_ISA、STUB_ISA_FAIL、
# STUB_ACT、STUB_DIR 决定。STUB_ACT 每行是“用例名 动作”，动作有
# pass、fail、fail2pass、pass2fail、skip、killed、hang、pass2hang；没写的用例按 pass。
# fail2pass / pass2fail / pass2hang 按调用次数切换，计数放在 $STUB_DIR/count.<用例名>：
# fail2pass 前 2 次 fail 之后 pass；pass2fail 和 pass2hang 第 1 次 pass，之后分别 fail、hang。
cat > "$TMP/sdcshield" <<'EOF'
#!/bin/bash
[ -n "${STUB_LOG:-}" ] && {
    echo "call $*" >> "$STUB_LOG"
    env | grep -E '^ADAPTIVE_[A-Z0-9_]+_COMBO=' | sed 's/^/env /' >> "$STUB_LOG"
}
list=0
isa=0
name=""
out=""
while [ $# -gt 0 ]; do
    case "$1" in
        --list-tests) list=1 ;;
        --list-tests-isa) isa=1 ;;
        -e) shift; name=$1 ;;
        -o) shift; out=$1 ;;
    esac
    shift
done
if [ "$list" = 1 ]; then
    cat "${STUB_LIST:-/dev/null}"
    exit 0
fi
if [ "$isa" = 1 ]; then
    if [ "${STUB_ISA_FAIL:-0}" = 1 ]; then
        echo "sdcshield: unrecognized option '--list-tests-isa'" >&2
        exit 64
    fi
    cat "${STUB_ISA:-/dev/null}"
    exit 0
fi
act=$(awk -v n="$name" '$1 == n { print $2 }' "${STUB_ACT:-/dev/null}" | head -1)
act=${act:-pass}
bump() {   # 该用例的调用计数加 1，输出新值
    local f="$STUB_DIR/count.$name" c
    c=$(cat "$f" 2>/dev/null || echo 0)
    c=$((c + 1))
    echo "$c" > "$f"
    echo "$c"
}
hang_run() {   # 挂住，收到 INT 后结束
    trap 'kill $p 2>/dev/null' INT
    sleep 60 &
    p=$!
    wait "$p"
    exit 0
}
write_fail() {
    printf -- "- { test: %s, result: fail }\nexit: fail\n" "$name" > "$out"
    exit 1
}
case "$act" in
    fail) write_fail ;;
    fail2pass)
        [ "$(bump)" -le 2 ] && write_fail ;;
    pass2fail)
        [ "$(bump)" -ge 2 ] && write_fail ;;
    pass2hang)
        [ "$(bump)" -ge 2 ] && hang_run ;;
    skip)
        printf -- "- { test: %s, result: skip }\nexit: pass\n" "$name" > "$out"
        exit 0 ;;
    killed)
        exit 124 ;;
    hang) hang_run ;;
esac
printf -- "- { test: %s, result: pass }\nexit: pass\n" "$name" > "$out"
exit 0
EOF
chmod +x "$TMP/sdcshield"

case "$(uname -m)" in
    aarch64|arm64) OTHER_ARCH=x86_64 ;;
    *) OTHER_ARCH=aarch64 ;;
esac

# 夹具清单（列：id family requires min_vl_bits quality arch kind combos decls file line）
cat > "$TMP/manifest.tsv" <<'EOF'
# id	family	requires	min_vl_bits	quality	arch	kind	combos	decls	file	line
movbe	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
movbe_dump	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
movbe_l1d	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
movbe_dump_golden	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
movbe_dump_probe_x	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
movbe_dump_probe_xn	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
neon_a	neon	none	0	2	any	test	0	1	tests/x.cpp	1
neon_b	neon	none	0	0	any	test	0	1	tests/x.cpp	1
skip_quality	neon	none	0	-1	any	test	0	1	tests/x.cpp	1
eigen_a	eigen	none	0	2	any	test	0	1	tests/x.cpp	1
zlib1	zlib	none	0	2	any	test	0	1	tests/x.cpp	1
zstd19	zlib	none	0	2	any	test	0	1	tests/x.cpp	1
sve_a	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve_b	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve_c	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve_d	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve_e	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve_f	sve	sve	0	2	any	test	0	1	tests/x.cpp	1
sve2_a	sve2	sve2	0	2	any	test	0	1	tests/x.cpp	1
sme_a	sme	sme	0	2	any	test	0	1	tests/x.cpp	1
adaptive_l3_sdc	neon	none	0	2	any	test	21	1	tests/x.cpp	1
adaptive_mem_sdc	neon	none	0	2	any	test	54	1	tests/x.cpp	1
adaptive_ldp_stp	neon	none	0	2	any	test	54	1	tests/x.cpp	1
adaptive_ldp_stp_intr	neon	none	0	2	any	test	27	1	tests/x.cpp	1
adaptive_ldp_stp_intr_l2	neon	none	0	2	any	test	27	1	tests/x.cpp	1
adaptive_ldp_stp_0203	neon	none	0	2	any	test	135	1	tests/x.cpp	1
unrunnable_test	nonsimd	none	0	2	any	test	0	1	tests/x.cpp	1
other_arch_only	nonsimd	none	0	2	@OTHER_ARCH@	test	0	1	tests/x.cpp	1
manual_test	nonsimd	none	0	2	any	manual	0	1	tests/x.cpp	1
macro_test	nonsimd	none	0	2	any	macro	0	1	tests/x.cpp	1
EOF
sed -i "s/@OTHER_ARCH@/$OTHER_ARCH/" "$TMP/manifest.tsv"

# 二进制全量（--list-tests-isa）：本架构的已编译测试（含 unrunnable_test）
awk -F'\t' -v other="$OTHER_ARCH" '!/^#/ && $6 != other && $7 == "test" {
    print $1 "\t" $3 "\t" $4 "\t" $5
}' "$TMP/manifest.tsv" > "$TMP/isa.txt"
# 本机可运行（--list-tests）：去掉 unrunnable_test
awk -F'\t' '$1 != "unrunnable_test" { print $1 }' "$TMP/isa.txt" > "$TMP/list.txt"
: > "$TMP/act.txt"

OUT=""
RC=0
LOG=""
# 运行 sdc_detect.sh。W、F、LIMIT、MAX_ROUNDS 是时间窗、全局报错阈值、每级上限、轮数上限（0 = 无限）；
# F 不设置时不注入 SDC_DETECT_FAILS，由脚本取默认值（默认 5 是否正确由 t_default_threshold_is_five 检查）。
# FUZZ 设为 0 表示允许运行 sdc-fuzzing；FUZZ_CMD 是代替 sdc-fuzzing 的命令。
# ISA_FILE / LIST_FILE / LIST_OVERRIDE 可把假二进制的 --list-tests-isa、--list-tests 和自定义名单换成别的文件。
# PRE_CMD 在结果目录建好之后、脚本启动之前执行，用来预置结果目录里的状态（如占位文件）。
# 默认无限循环，所以没有用 --once 或 MAX_ROUNDS 限定的用例必须靠报错阈值或 Ctrl-C 停下来。
run_detect() {
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    [ -n "${PRE_CMD:-}" ] && eval "$PRE_CMD"
    LOG="$OUT/stub.log"
    : > "$LOG"
    rm -f "$TMP"/count.*   # 假 sdcshield 的按次数切换动作（fail2pass 等）计数放在 STUB_DIR 下，每次运行从 0 开始
    RC=0
    local ea=(
        "SDC_BIN=$TMP/sdcshield" "STUB_LOG=$LOG" "STUB_LIST=${LIST_FILE:-$TMP/list.txt}"
        "STUB_ISA=${ISA_FILE:-$TMP/isa.txt}" "STUB_ISA_FAIL=${ISA_FAIL:-0}"
        "STUB_ACT=$TMP/act.txt" "STUB_DIR=$TMP" "SDC_DETECT_OUT=$OUT"
        "SDC_DETECT_MANIFEST=${MANIFEST_FILE:-$TMP/manifest.tsv}"
        "SDC_DETECT_FEATURES=${DETECT_FEATURES:-asimd sve}"
        "SDC_DETECT_SKIP_FUZZING=${FUZZ:-1}" "SDC_DETECT_WINDOW=${W:-60}"
        "SDC_DETECT_LIMIT=${LIMIT:-0}" "SDC_DETECT_MAX_ROUNDS=${MAX_ROUNDS:-0}"
        "SDC_DETECT_FUZZ_CMD=${FUZZ_CMD:-true}"
    )
    [ -n "${F:-}" ] && ea+=("SDC_DETECT_FAILS=$F")
    if [ -n "${LIST_OVERRIDE:-}" ]; then
        ea+=("SDC_DETECT_LIST_FILE=$LIST_OVERRIDE")
    fi
    env "${ea[@]}" bash "$DETECT" "$@" > "$OUT.stdout" 2>&1 || RC=$?
}

summary_lines() {   # summary.txt 里除列名和结果行以外的行
    grep -vE '^#|^result\|' "$OUT/summary.txt" 2>/dev/null
}
final_line() { grep '^result|' "$OUT/summary.txt" 2>/dev/null | tail -1; }
called() { grep -cE "call .* -e $1( |\$)" "$LOG"; }
report_line() { grep -m1 "^$1" "$OUT.stdout" 2>/dev/null; }
dry_output() { awk 'f { print $1"|"$2"|"$3 } /^Will run/ { f=1 }' "$OUT.stdout"; }

check() {   # 用例名 函数名
    local name=$1 fn=$2
    if ( set +e; "$fn" ); then
        echo "PASS $name"
        PASS=$((PASS + 1))
    else
        echo "FAIL $name"
        FAILED=$((FAILED + 1))
    fi
}
err() { echo "      $*"; exit 1; }

t_dry_run_lists_order() {
    run_detect 920b --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    local out
    out=$(dry_output | awk -F'|' '{ print $2 }' | tr '\n' ' ')
    [ "$out" = "sve_a sve_b sve_c sve_d sve_e sve_f zlib1 zstd19 " ] || err "执行集是：$out"
    local levels
    levels=$(dry_output | awk -F'|' '{ print $1 }' | uniq | tr '\n' ' ')
    [ "$levels" = "sve zlib " ] || err "级别顺序不对：$levels"
    [ "$(grep -c 'call .* -e ' "$LOG")" = 0 ] || err "--dry-run 不应该运行用例"
}

t_default_families_per_model() {
    local m want
    while IFS='|' read -r m want; do
        run_detect "$m" --dry-run
        [ "$RC" -eq 0 ] || err "$m 退出码是 $RC"
        local got
        got=$(dry_output | awk -F'|' '{ print $2 }' | tr '\n' ' ')
        [ "$got" = "$want " ] || err "$m 默认执行集是 [$got]，应为 [$want ]"
    done <<'EOF'
920|neon_a neon_b eigen_a
920b|sve_a sve_b sve_c sve_d sve_e sve_f zlib1 zstd19
920f|sve2_a sve_a sve_b sve_c sve_d sve_e sve_f sme_a
950|sve2_a sve_a sve_b sve_c sve_d sve_e sve_f zlib1 zstd19
EOF
}

t_model_autodetect() {
    local f m
    while IFS='|' read -r f m; do
        DETECT_FEATURES="$f" run_detect --dry-run
        [ "$RC" -eq 0 ] || err "Features=[$f] 退出码是 $RC"
        report_line "Model" | grep -q "Model     : $m (auto-detected" \
            || err "Features=[$f] 识别结果不是 $m：$(report_line Model)"
    done <<'EOF'
asimd|920
asimd sve|920b
asimd sve sve2|950
asimd sve sve2 sme|920f
EOF
}

t_no_args_prints_help() {
    run_detect
    [ "$RC" -eq 0 ] || err "无参数退出码是 $RC"
    grep -q '^Usage:' "$OUT.stdout" || err "无参数没有打印 Usage"
    grep -q 'SDC_DETECT_WINDOW' "$OUT.stdout" || err "帮助里没有环境变量说明"
    grep -q -- '--dry-run' "$OUT.stdout" || err "帮助里没有 --dry-run 说明"
    [ "$(grep -c 'call ' "$LOG")" = 0 ] || err "无参数不应调用 sdcshield"
}

t_auto_keyword_autodetects() {
    DETECT_FEATURES="asimd sve" run_detect auto --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    report_line "Model" | grep -q "Model     : 920b (auto-detected" || err "auto 识别行是：$(report_line Model)"
}

t_model_explicit_override() {
    DETECT_FEATURES="asimd sve sve2 sme" run_detect 920b --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    report_line "Model" | grep -q "Model     : 920b (explicitly specified" || err "型号行是：$(report_line Model)"
    local got
    got=$(dry_output | awk -F'|' '{ print $2 }' | tr '\n' ' ')
    [ "$got" = "sve_a sve_b sve_c sve_d sve_e sve_f zlib1 zstd19 " ] || err "执行集是：$got"
    # 型号能力高于本机的提示必须进入 report.txt
    DETECT_FEATURES="asimd sve" run_detect 950 --dry-run
    report_line "Hint" | grep -q 'model 950 requires SVE2' || err "报告里没有 950 的 SVE2 提示：$(report_line Hint)"
}

t_report_counts() {
    run_detect 920b --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    report_line "Manifest" | grep -q 'source declarations: 30, applicable to this arch: 29, manual: 1' || err "清单行是：$(report_line Manifest)"
    report_line "Binary" | grep -q -- '--list-tests-isa lists 27' || err "二进制行是：$(report_line Binary)"
    report_line "Source-only" | grep -q 'Source-only: 1 (other-arch 1, not-compiled 0)' || err "差集行是：$(report_line Source-only)"
    report_line "Binary-only" | grep -q 'Binary-only: 0' || err "差集行是：$(report_line Binary-only)"
    report_line "Requires-mismatch" | grep -q 'Requires-mismatch: 0' || err "requires 行是：$(report_line Requires-mismatch)"
    report_line "Model-supported" | grep -q 'Model-supported / runnable / selected: 25 / 24 / 8' || err "计数行是：$(report_line Model-supported)"
}

t_unrunnable_tests_are_excluded() {
    run_detect 920b --dry-run
    grep -q '|unrunnable_test|' < <(dry_output) && err "dry-run 列出了不可运行的用例"
    run_detect 920b --once
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(called unrunnable_test)" = 0 ] || err "运行了本机不能运行的用例"
}

t_fallback_without_list_tests_isa() {
    ISA_FAIL=1 run_detect 920b --dry-run
    [ "$RC" -eq 0 ] || err "回退路径退出码是 $RC"
    report_line "Binary" | grep -q -- '--list-tests-isa unsupported' || err "二进制行是：$(report_line Binary)"
    [ "$(dry_output | wc -l)" = 8 ] || err "回退后的执行集是 $(dry_output | wc -l) 个用例"
}

t_report_bin_only_and_mismatch() {
    cp "$TMP/isa.txt" "$TMP/isa-bonly.txt"
    printf 'bin_only_test\tnone\t0\t2\n' >> "$TMP/isa-bonly.txt"
    ISA_FILE="$TMP/isa-bonly.txt" run_detect 920b --dry-run
    report_line "Binary-only" | grep -q 'Binary-only: 1: bin_only_test' \
        || err "差集行是：$(report_line Binary-only)"
    awk -F'\t' 'BEGIN{OFS="\t"} $1=="sve_a"{$2="none"} {print}' "$TMP/isa.txt" > "$TMP/isa-mismatch.txt"
    ISA_FILE="$TMP/isa-mismatch.txt" run_detect 920b --dry-run
    report_line "Requires-mismatch" | grep -q 'Requires-mismatch: 1: sve_a' || err "requires 行是：$(report_line Requires-mismatch)"
}

t_combo_table_matches_readme() {
    local name n m
    while read -r name n; do
        m=$(awk -F'\t' -v n="$name" '$1 == n { print $8 }' "$ROOT/scripts/run/sdc_detect_manifest.tsv")
        [ "$m" = "$n" ] || err "$name 在清单里是 $m 个组合，README 写的是 $n"
    done < <(awk -F'|' '/^\| `adaptive_[a-z0-9_]+` \| [0-9]+ \|/ { gsub(/`| /, "", $2); gsub(/ /, "", $3); print $2, $3 }' "$ROOT/README.md")
}

t_default_vs_full_adaptive() {
    run_detect 920 --dry-run
    grep -q '|adaptive_l3_sdc|' < <(dry_output) && err "默认模式不应展开 adaptive"
    grep -q '|skip_quality|' < <(dry_output) && err "默认模式不应包含 SKIP 质量用例"
    run_detect 920 full --dry-run
    [ "$RC" -eq 0 ] || err "full 退出码是 $RC"
    local a n
    a=$(dry_output | awk -F'|' '$1 == "adaptive"' | wc -l)
    n=$(dry_output | wc -l)
    [ "$a" = 318 ] || err "full 的 adaptive 组合数是 $a，应为 318"
    [ "$n" = 330 ] || err "920 full 执行集是 $n，应为 330（12 非 adaptive + 318 组合）"
    grep -q '|skip_quality|' < <(dry_output) || err "full 应包含 SKIP 质量用例"
    local combos
    combos=$(dry_output | awk -F'|' '$1 == "adaptive" && $2 == "adaptive_l3_sdc" { print $3 }' | tr '\n' ' ')
    [ "$combos" = "0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 " ] \
        || err "adaptive_l3_sdc 的组合号不对：$combos"
}

t_custom_list_file() {
    printf 'movbe\nadaptive_l3_sdc#5\n\n# 注释\nmrn_rmw\n' > "$TMP/custom.txt"
    LIST_OVERRIDE="$TMP/custom.txt" run_detect --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(dry_output)" = "$(printf 'custom|movbe|-\ncustom|adaptive_l3_sdc|5\ncustom|mrn_rmw|-')" ] \
        || err "输出是：$(dry_output | tr '\n' ' ')"
}

t_custom_list_uppercase_ids() {
    # 真实清单含大写字母的用例 id（如 mesh_upi_avx2_read_L3_int），名单校验不能只认小写
    printf 'movbe\nmesh_upi_avx2_read_L3_int\nmesh_upi_sve_read_L3_int#3\n' > "$TMP/custom_upper.txt"
    LIST_OVERRIDE="$TMP/custom_upper.txt" run_detect --dry-run
    [ "$RC" -eq 0 ] || err "大写用例 id 被拒绝：rc=$RC $(tail -2 "$OUT.stdout")"
    [ "$(dry_output)" = "$(printf 'custom|movbe|-\ncustom|mesh_upi_avx2_read_L3_int|-\ncustom|mesh_upi_sve_read_L3_int|3')" ] \
        || err "输出是：$(dry_output | tr '\n' ' ')"
    # 仍拒绝非法字符（连字符等）
    printf 'bad-name\n' > "$TMP/custom_bad.txt"
    LIST_OVERRIDE="$TMP/custom_bad.txt" run_detect --dry-run
    [ "$RC" -eq 1 ] || err "非法名单行未被拒绝：rc=$RC"
    grep -q 'unrecognized line in list file' "$OUT.stdout" || err "缺少非法行提示"
}

t_report_ids_empty_sections() {
    # 空段不应多出一个空行：binary-only / requires-mismatch 空时，段头应紧邻下一段头
    run_detect 920b --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    local f="$OUT/report-ids.txt"
    [ -f "$f" ] || err "缺少 report-ids.txt"
    awk '
        prev == "binary-only:" && $0 != "requires-mismatch:" { bad = 1 }
        prev == "requires-mismatch:" && $0 != "selected:" { bad = 1 }
        { prev = $0 }
        END { exit bad }
    ' "$f" || err "空段存在多余空行：$(cat "$f")"
}

t_empty_list_fails() {
    # 名单里只有注释时没有任何可运行的用例，必须按准备失败退出，不能假装跑完
    printf '# only comment\n' > "$TMP/empty.txt"
    LIST_OVERRIDE="$TMP/empty.txt" run_detect 920b --once
    [ "$RC" -eq 1 ] || err "空名单应 FATAL rc=1，实际 $RC"
    grep -q 'execution list is empty' "$OUT.stdout" || err "缺少空名单提示"
}

# ---- 停止规则（全局口径：所有用例累计报错，达到 SDC_DETECT_FAILS 即停）----
# summary 行格式：round|level|test|combo|fails|seconds|verdict|total
#   fails=本窗口报错次数，total=写这一行时的全局累计；[0-9]+ 是用时秒数

t_stops_at_global_threshold() {
    printf 'sve_a fail\n' > "$TMP/act.txt"
    F=3 run_detect 920b --once
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(called sve_a)" = 3 ] || err "应重跑至全局 3 次"
    [ "$(called sve_b)" = 0 ] || err "达标后不应跑下一用例"
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|3\|[0-9]+\|failed\|3$' || err "summary 行错"
    [ "$(final_line)" = "result|SDC detected: 3 failures in 1 rounds (last: sve_a round 1)" ] || err "结果行：$(final_line)"
    # 每次报错立刻在控制台打印一行，带全局序号、轮次、用例和 yaml 路径（yaml 在轮目录内）
    [ "$(grep -c '^FAIL #' "$OUT.stdout")" = 3 ] || err "FAIL 行数是 $(grep -c '^FAIL #' "$OUT.stdout")，应为 3"
    grep -qF "FAIL #1 round=1 test=sve_a combo=- yaml=$OUT/round-0001/001_sve_a.1.yaml" "$OUT.stdout" \
        || err "缺少第一次报错的控制台行：$(grep '^FAIL #' "$OUT.stdout" | head -1)"
}

t_scattered_failures_accumulate() {
    # 报错分散在不同用例上也要累计：sve_a 两次（之后 pass）、sve_b 一次，合计 3 次即停
    printf 'sve_a fail2pass\nsve_b fail\n' > "$TMP/act.txt"
    F=3 run_detect 920b --once
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|2\|[0-9]+\|failed\|2$' || err "sve_a 行错"
    summary_lines | grep -qE '^1\|sve\|sve_b\|-\|1\|[0-9]+\|failed\|3$' || err "sve_b 行错"
    [ "$(final_line)" = "result|SDC detected: 3 failures in 1 rounds (last: sve_b round 1)" ] || err "结果行：$(final_line)"
}

t_default_threshold_is_five() {
    printf 'sve_a fail\n' > "$TMP/act.txt"
    run_detect 920b --once
    [ "$(called sve_a)" = 5 ] || err "默认阈值应为 5，实际调用 $(called sve_a)"
    [ "$(final_line)" = "result|SDC detected: 5 failures in 1 rounds (last: sve_a round 1)" ] || err "结果行：$(final_line)"
}

t_fails_one_stops_immediately() {
    printf 'sve_a fail\n' > "$TMP/act.txt"
    F=1 run_detect 920b --once
    [ "$(called sve_a)" = 1 ] || err "FAILS=1 不应重跑"
    [ "$(called sve_b)" = 0 ] || err "FAILS=1 不应跑下一用例"
}

t_reruns_until_fail_threshold() {
    printf 'sve_a fail\n' > "$TMP/act.txt"
    F=3 run_detect 920b
    [ "$(called sve_a)" = 3 ] || err "sve_a 被调用了 $(called sve_a) 次，应为 3 次"
    local t bad=0
    for t in $(grep -E 'call .* -e sve_a( |$)' "$LOG" | sed -E 's/.* -t ([0-9]+).*/\1/'); do
        [ "$t" -le 60000 ] || bad=1
    done
    [ "$bad" = 0 ] || err "有一次运行的 -t 超过了时间窗"
}

t_fail_then_pass_is_recorded() {
    # 窗口内报错后转 pass：记 failed 行（fails=2、total=2），未达阈值所以继续下一个用例
    printf 'sve_a fail2pass\n' > "$TMP/act.txt"
    F=3 run_detect 920b --once
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|2\|[0-9]+\|failed\|2$' || err "这一行是：$(summary_lines | grep '|sve_a|')"
    [ "$(called sve_b)" = 1 ] || err "没有继续运行下一个用例"
}

t_skip_is_recorded() {
    printf 'sve_a skip\n' > "$TMP/act.txt"
    run_detect 920b --once
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|0\|[0-9]+\|skipped\|0$' || err "这一行是：$(summary_lines | grep '|sve_a|')"
    [ "$(called sve_a)" = 1 ] || err "被跳过的用例被调用了 $(called sve_a) 次"
}

t_killed_run_is_incomplete() {
    printf 'sve_a killed\n' > "$TMP/act.txt"
    run_detect 920b --once
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|0\|[0-9]+\|incomplete\|0$' || err "这一行是：$(summary_lines | grep '|sve_a|')"
    [ "$(called sve_b)" = 1 ] || err "没有继续运行下一个用例"
}

t_combo_env_is_passed() {
    : > "$TMP/act.txt"
    run_detect 920 full --once
    grep -qx 'env ADAPTIVE_L3_SDC_COMBO=0' "$LOG" || err "没有收到组合号 0"
    grep -qx 'env ADAPTIVE_L3_SDC_COMBO=20' "$LOG" || err "没有收到组合号 20"
    [ "$(called adaptive_l3_sdc)" = 21 ] || err "adaptive_l3_sdc 被调用了 $(called adaptive_l3_sdc) 次，应为 21 次"
}

t_ctrl_c_writes_summary() {
    printf 'sve_a hang\n' > "$TMP/act.txt"
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    ( trap - INT; exec env SDC_BIN="$TMP/sdcshield" STUB_LOG="$LOG" STUB_LIST="$TMP/list.txt" \
        STUB_ISA="$TMP/isa.txt" STUB_ISA_FAIL=0 STUB_ACT="$TMP/act.txt" STUB_DIR="$TMP" \
        SDC_DETECT_MANIFEST="$TMP/manifest.tsv" SDC_DETECT_FEATURES="asimd sve" \
        SDC_DETECT_OUT="$OUT" SDC_DETECT_SKIP_FUZZING=1 bash "$DETECT" 920b ) > "$OUT.stdout" 2>&1 &
    local pid=$!
    sleep 2
    kill -INT "$pid"
    RC=0
    wait "$pid" || RC=$?
    [ "$RC" = 2 ] || err "退出码是 $RC，应为 2"
    summary_lines | grep -qE '^1\|sve\|sve_a\|-\|0\|[0-9]+\|incomplete\|0$' || err "这一行是：$(summary_lines | grep '|sve_a|')"
    [ "$(final_line)" = "result|interrupted (fails_total=0, rounds=1)" ] || err "结果行是：$(final_line)"
    sleep 1
    pgrep -f "$TMP/sdcshield" > /dev/null && err "假的 sdcshield 还在运行"
    return 0
}

# ---- sdc-fuzzing：只在第 1 轮末尾生成一次，生成且本机可运行的用例并入名单参加后续轮次 ----
# 全局口径下"未检出"= 名单全部 pass 跑完，所以这几项都把 act.txt 清空（没写的用例按 pass），
# 避免前面用例留下的 fail 让流程在到达 sdc-fuzzing 之前就停止。
# 夹具清单的 full 名单有 331 项，每轮要跑约 5 秒；这些用例检验的是 fuzzing 钩子，所以一律用
# 单项自定义名单（LIST_OVERRIDE）配合 full 模式：钩子只看 MODE=full，每轮只有名单里的 1 项加生成用例。

# 让假二进制"收录"sdc-fuzzing 的生成用例：把用例加进 --list-tests-isa / --list-tests 的副本
# （run_fuzzing 只运行 --list-tests 里有的生成用例）。用副本是为了不污染后面用例共享的 isa.txt / list.txt。
# 声明生成用例的源文件（run_fuzzing 从 tests/cpu/sdc_fuzzing/*.cpp 扫描用例名）不在这里预先放好，
# 而是由假的 sdc-fuzzing（write_gen_fuzz 写出的 gen_fuzz.sh）在运行时真正写出来：脚本必须在运行
# sdc-fuzzing 之后才扫描，先扫描再生成的话一个生成用例都找不到。
add_generated_stub() {   # 用例名…
    local n
    cp "$TMP/isa.txt" "$TMP/isa-fuzz.txt"
    cp "$TMP/list.txt" "$TMP/list-fuzz.txt"
    for n in "$@"; do
        printf '%s\tnone\t0\t2\n' "$n" >> "$TMP/isa-fuzz.txt"
        printf '%s\n' "$n" >> "$TMP/list-fuzz.txt"
    done
}
write_gen_fuzz() {   # 用例名…：生成假的 sdc-fuzzing 命令，运行时把每个用例的源文件写进扫描目录
    local n
    {
        echo '#!/bin/bash'
        for n in "$@"; do
            cat <<EOF
mkdir -p "$ROOT/tests/cpu/sdc_fuzzing"
printf 'DECLARE_TEST($n, "x")\n' > "$ROOT/tests/cpu/sdc_fuzzing/$n.cpp"
EOF
        done
    } > "$TMP/gen_fuzz.sh"
}
remove_generated_stubs() {   # 用例名…
    local n
    for n in "$@"; do rm -f "$ROOT/tests/cpu/sdc_fuzzing/$n.cpp"; done
    rmdir "$ROOT/tests/cpu/sdc_fuzzing" 2>/dev/null
}

t_fuzzing_runs_when_not_detected() {
    # 未检出时第 1 轮末尾运行一次 sdc-fuzzing；第 2 轮不再运行
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    rm -f "$TMP/fuzz.log"
    printf '#!/bin/bash\necho run >> "%s"\n' "$TMP/fuzz.log" > "$TMP/fake_fuzz.sh"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/fake_fuzz.sh" run_detect 920b full
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(wc -l < "$TMP/fuzz.log" 2>/dev/null || echo 0)" = 1 ] || err "sdc-fuzzing 被调用的次数不对"
    [ "$(final_line)" = "result|no SDC in 2 rounds (fails_total=0); sdc-fuzzing ran" ] || err "结果行是：$(final_line)"
}

t_fuzzing_skipped_when_detected() {
    # 达到停止条件之后不再运行 sdc-fuzzing（MAX_ROUNDS=2 只是兜底，第 1 轮就应因报错达标而停止）
    rm -f "$TMP/fuzz.log"
    printf 'sve_a fail\nsve_b fail\nsve_c fail\nsve_d fail\nsve_e fail\n' > "$TMP/act.txt"
    F=2 MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/fake_fuzz.sh" run_detect 920b full
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(final_line)" = "result|SDC detected: 2 failures in 1 rounds (last: sve_a round 1)" ] || err "结果行是：$(final_line)"
    [ ! -e "$TMP/fuzz.log" ] || err "达到停止条件之后还运行了 sdc-fuzzing"
}

t_fuzzing_failure_is_reported() {
    : > "$TMP/act.txt"
    printf '#!/bin/bash\nexit 3\n' > "$TMP/fail_fuzz.sh"
    F=2 FUZZ=0 FUZZ_CMD="bash $TMP/fail_fuzz.sh" run_detect 920b full --once
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    final_line | grep -q 'sdc-fuzzing failed (exit code 3)' || err "结果行是：$(final_line)"
    [ "$(summary_lines | wc -l)" -ge 1 ] || err "之前的检测结果丢了"
}

t_fuzzing_failure_not_counted() {
    # 生成失败（rc≠0）只在结果行记备注，不计入全局报错计数，轮次照常推进
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    printf '#!/bin/bash\nexit 3\n' > "$TMP/fail_fuzz.sh"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/fail_fuzz.sh" run_detect 920b full
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(final_line)" = "result|no SDC in 2 rounds (fails_total=0); sdc-fuzzing failed (exit code 3)" ] || err "结果行：$(final_line)"
    [ "$(grep -c '^FAIL #' "$OUT.stdout")" = 0 ] || err "生成失败不应记为用例报错"
    [ "$(summary_lines | wc -l)" = 2 ] || err "summary 应只有两轮各 1 行用例结果，实际：$(summary_lines | tr '\n' ' ')"
}

t_fuzzing_generates_once() {
    # sdc-fuzzing 只在第 1 轮末尾生成一次，第 2、3 轮不再调用
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    rm -f "$TMP/fuzz.log"
    printf '#!/bin/bash\necho run >> "%s"\n' "$TMP/fuzz.log" > "$TMP/fake_fuzz.sh"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=3 FUZZ=0 FUZZ_CMD="bash $TMP/fake_fuzz.sh" run_detect 920b full
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(wc -l < "$TMP/fuzz.log" 2>/dev/null || echo 0)" = 1 ] || err "生成应只执行一次，实际 $(wc -l < "$TMP/fuzz.log" 2>/dev/null || echo 0) 次"
    [ "$(final_line)" = "result|no SDC in 3 rounds (fails_total=0); sdc-fuzzing ran" ] || err "结果行是：$(final_line)"
}

t_generated_tests_join_next_round() {
    # 生成且本机可运行的用例以 sdc-fuzzing 级别追加进 list.txt：第 1 轮末尾立即运行一遍，
    # 第 2 轮随名单重读再运行一遍，两轮的 summary 各有一行。源文件由假的 sdc-fuzzing 在运行时写出，
    # 所以这一项同时钉住"先运行 sdc-fuzzing、后扫描生成用例"的顺序。
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    add_generated_stub sdc_fuzzing_selftest_stub
    write_gen_fuzz sdc_fuzzing_selftest_stub
    local rc=0 written=0
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] || err "桩文件在运行前就已存在"
    LIST_OVERRIDE="$TMP/one.txt" ISA_FILE="$TMP/isa-fuzz.txt" LIST_FILE="$TMP/list-fuzz.txt" \
        MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/gen_fuzz.sh" run_detect 920b full || rc=$?
    [ -f "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] && written=1
    remove_generated_stubs sdc_fuzzing_selftest_stub
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] || err "没有清理生成的文件"
    [ "$written" = 1 ] || err "假的 sdc-fuzzing 没有写出源文件，无法证明生成后扫描"
    [ "$rc" -eq 0 ] || err "退出码是 $rc"
    [ "$(called sdc_fuzzing_selftest_stub)" = 2 ] || err "生成的用例应运行 2 次（第 1 轮末尾 + 第 2 轮），实际 $(called sdc_fuzzing_selftest_stub) 次"
    summary_lines | grep -qE '^1\|sdc-fuzzing\|sdc_fuzzing_selftest_stub\|-\|0\|[0-9]+\|no-error\|0$' || err "第 1 轮结果里没有生成的用例：$(summary_lines | tr '\n' ' ')"
    summary_lines | grep -qE '^2\|sdc-fuzzing\|sdc_fuzzing_selftest_stub\|-\|0\|[0-9]+\|no-error\|0$' || err "第 2 轮结果里没有生成的用例：$(summary_lines | tr '\n' ' ')"
    [ "$(final_line)" = "result|no SDC in 2 rounds (fails_total=0); sdc-fuzzing ran" ] || err "结果行是：$(final_line)"
    grep -qx 'sdc-fuzzing|sdc_fuzzing_selftest_stub|-' "$OUT/list.txt" || err "生成的用例没有追加进 list.txt：$(tr '\n' ' ' < "$OUT/list.txt")"
    # 生成用例在名单里排第 2 位；每轮 IDX 从 1 重新编号，所以两轮里它的 yaml 文件名相同
    [ -f "$OUT/round-0001/002_sdc_fuzzing_selftest_stub.1.yaml" ] && [ -f "$OUT/round-0002/002_sdc_fuzzing_selftest_stub.1.yaml" ] \
        || err "生成用例的 yaml 文件名不对：$(ls "$OUT/round-0001" "$OUT/round-0002" | tr '\n' ' ')"
}

t_generated_tests_respect_limit() {
    # SDC_DETECT_LIMIT 对 sdc-fuzzing 级别同样生效：超出上限的生成用例不进名单，第 1 轮末尾也不运行
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    add_generated_stub sdc_fuzzing_selftest_stub sdc_fuzzing_selftest_stub2
    write_gen_fuzz sdc_fuzzing_selftest_stub sdc_fuzzing_selftest_stub2
    local rc=0
    LIST_OVERRIDE="$TMP/one.txt" ISA_FILE="$TMP/isa-fuzz.txt" LIST_FILE="$TMP/list-fuzz.txt" \
        LIMIT=1 MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/gen_fuzz.sh" run_detect 920b full || rc=$?
    remove_generated_stubs sdc_fuzzing_selftest_stub sdc_fuzzing_selftest_stub2
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] || err "没有清理生成的文件"
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub2.cpp" ] || err "没有清理生成的第二个文件"
    [ "$rc" -eq 0 ] || err "退出码是 $rc"
    # 扫描顺序取决于文件名排序（随 locale 变化），不限定是哪一个进名单：恰好一个每轮运行 1 次，另一个不运行
    local a b
    a=$(called sdc_fuzzing_selftest_stub); b=$(called sdc_fuzzing_selftest_stub2)
    { { [ "$a" = 2 ] && [ "$b" = 0 ]; } || { [ "$a" = 0 ] && [ "$b" = 2 ]; }; } \
        || err "应恰好一个生成用例每轮运行 1 次，实际 stub=$a stub2=$b"
    [ "$(grep -c '^sdc-fuzzing|' "$OUT/list.txt")" = 1 ] || err "list.txt 里应只有 1 个生成用例：$(tr '\n' ' ' < "$OUT/list.txt")"
}

t_once_runs_generated_tests_once() {
    # --once 下 fuzzing 兜底仍然有效，且不会因此多开一轮：第 1 轮末尾生成用例立即运行一遍（恰好 1 次），
    # 之后不开第 2 轮。环境变量给的更大轮数上限被 --once 压住。
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    add_generated_stub sdc_fuzzing_selftest_stub
    write_gen_fuzz sdc_fuzzing_selftest_stub
    local rc=0 written=0
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] || err "桩文件在运行前就已存在"
    LIST_OVERRIDE="$TMP/one.txt" ISA_FILE="$TMP/isa-fuzz.txt" LIST_FILE="$TMP/list-fuzz.txt" \
        MAX_ROUNDS=5 FUZZ=0 FUZZ_CMD="bash $TMP/gen_fuzz.sh" run_detect 920b full --once || rc=$?
    [ -f "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] && written=1
    remove_generated_stubs sdc_fuzzing_selftest_stub
    [ ! -e "$ROOT/tests/cpu/sdc_fuzzing/sdc_fuzzing_selftest_stub.cpp" ] || err "没有清理生成的文件"
    [ "$written" = 1 ] || err "假的 sdc-fuzzing 没有写出源文件"
    [ "$rc" -eq 0 ] || err "退出码是 $rc"
    [ "$(called sdc_fuzzing_selftest_stub)" = 1 ] || err "--once 下生成用例应恰好运行 1 次，实际 $(called sdc_fuzzing_selftest_stub) 次"
    [ "$(called sve_a)" = 1 ] || err "--once 下名单用例应只跑 1 轮，实际 $(called sve_a) 次"
    summary_lines | grep -qE '^1\|sdc-fuzzing\|sdc_fuzzing_selftest_stub\|-\|0\|[0-9]+\|no-error\|0$' || err "第 1 轮结果里没有生成的用例：$(summary_lines | tr '\n' ' ')"
    [ "$(summary_lines | wc -l)" = 2 ] || err "summary 应只有第 1 轮的 2 行用例结果，实际：$(summary_lines | tr '\n' ' ')"
    [ "$(final_line)" = "result|no SDC in 1 rounds (fails_total=0); sdc-fuzzing ran" ] || err "结果行是：$(final_line)"
    [ ! -d "$OUT/round-0002" ] || err "--once 不应开第 2 轮"
    grep -qx 'sdc-fuzzing|sdc_fuzzing_selftest_stub|-' "$OUT/list.txt" || err "生成的用例没有追加进 list.txt：$(tr '\n' ' ' < "$OUT/list.txt")"
}

t_fuzzing_skipped_in_package_layout() {
    # 随包布局没有 sdc-fuzzing：只在第 1 轮末尾写一行 skipped 说明，轮次照常推进
    local pkg="$TMP/pkg"
    rm -rf "$pkg"; mkdir -p "$pkg"
    cp "$TMP/sdcshield" "$pkg/sdcshield"
    cp "$DETECT" "$pkg/sdc_detect.sh"
    cp "$TMP/manifest.tsv" "$pkg/sdc_detect_manifest.tsv"
    chmod +x "$pkg/sdcshield" "$pkg/sdc_detect.sh"
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    printf 'sve_a pass\n' > "$TMP/act.txt"
    RC=0
    env STUB_LOG="$LOG" STUB_LIST="$TMP/list.txt" STUB_ISA="$TMP/isa.txt" STUB_ISA_FAIL=0 \
        STUB_ACT="$TMP/act.txt" STUB_DIR="$TMP" SDC_DETECT_OUT="$OUT" \
        SDC_DETECT_FEATURES="asimd sve" SDC_DETECT_LIMIT=2 SDC_DETECT_MAX_ROUNDS=2 \
        bash "$pkg/sdc_detect.sh" 920b full > "$OUT.stdout" 2>&1 || RC=$?
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(final_line)" = "result|no SDC in 2 rounds (fails_total=0); sdc-fuzzing not present in package, fallback skipped" ] || err "结果行是：$(final_line)"
    [ "$(summary_lines | grep -c '|sdc-fuzzing|sdc-fuzzing|')" = 1 ] || err "skipped 说明应只出现一次：$(summary_lines | grep 'sdc-fuzzing' | tr '\n' ' ')"
    grep -q '^== round 2 start ' "$OUT.stdout" || err "第 2 轮没有照常开始"
}

# ---- 轮次循环（默认一轮接一轮直到累计报错达标；--once 或 SDC_DETECT_MAX_ROUNDS 限定轮数）----
# 每个用例都自己重写 act.txt：前面用例留下的 fail/hang 动作会让这里"应跑 N 轮"的断言失真。
# 轮首横幅：== round <N> start <ISO时间戳> (fails_total=<K>)

t_cross_round_accumulation() {
    # 第 1 轮 pass、第 2 轮才报错：报错跨轮累计，第 2 轮凑满阈值即停
    printf 'sve_a pass2fail\n' > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" F=2 run_detect 920b
    [ "$RC" -eq 0 ] || err "rc=$RC"
    # 每轮开始打印轮次号、起点时间戳和当时的全局累计；脚本本身不计算 time-to-fail，这个时间戳是
    # 消费方计算 ttf 时的参考点
    grep -qE '^== round 1 start [0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}[+-][0-9]{4} \(fails_total=0\)$' "$OUT.stdout" \
        || err "第1轮横幅：$(grep '^== round' "$OUT.stdout" | tr '\n' ' ')"
    grep -qE '^== round 2 start [0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}[+-][0-9]{4} \(fails_total=0\)$' "$OUT.stdout" \
        || err "第2轮横幅：$(grep '^== round' "$OUT.stdout" | tr '\n' ' ')"
    summary_lines | grep -qE '^1\|custom\|sve_a\|-\|0\|[0-9]+\|no-error\|0$' || err "第1轮行错"
    summary_lines | grep -qE '^2\|custom\|sve_a\|-\|2\|[0-9]+\|failed\|2$' || err "第2轮行错"
    [ "$(final_line)" = "result|SDC detected: 2 failures in 2 rounds (last: sve_a round 2)" ] || err "结果行：$(final_line)"
    # 每轮一个独立子目录，yaml 和 console 都落在轮目录内，顶层不再放 yaml
    [ -d "$OUT/round-0001" ] && [ -d "$OUT/round-0002" ] || err "轮目录缺失"
    ls "$OUT/round-0002/"*.yaml >/dev/null 2>&1 || err "第2轮 yaml 未落轮目录"
    ls "$OUT/round-0002/"*.yaml.console >/dev/null 2>&1 || err "第2轮 console 未落轮目录"
    [ -z "$(ls "$OUT"/*.yaml 2>/dev/null)" ] || err "顶层目录不应再有 yaml"
    [ ! -d "$OUT/round-0003" ] || err "达标后不应开第 3 轮"
}

t_max_rounds_exhaustion() {
    # 达到轮数上限仍未检出：正常收尾 rc=0，结果行注明轮数和累计
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 run_detect 920b
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(called sve_a)" = 2 ] || err "应跑 2 轮，实际调用 $(called sve_a) 次"
    [ "$(final_line)" = "result|no SDC in 2 rounds (fails_total=0)" ] || err "结果行：$(final_line)"
    [ "$(summary_lines | wc -l)" = 2 ] || err "summary 应有 2 行用例结果"
    [ ! -d "$OUT/round-0003" ] || err "达到 MAX_ROUNDS 后不应开第 3 轮"
    # 每轮 IDX 从 1 重新编号：同一用例在两轮里的 yaml 文件名相同，都是 001_<用例名>.1.yaml
    [ -f "$OUT/round-0001/001_sve_a.1.yaml" ] && [ -f "$OUT/round-0002/001_sve_a.1.yaml" ] \
        || err "第 2 轮的 yaml 没有从 001_ 重新编号：$(ls "$OUT/round-0001" "$OUT/round-0002" | tr '\n' ' ')"
}

t_empty_list_midrun_fails() {
    # 每轮开头检查名单文件：运行中 list.txt 被清空时按准备失败退出，不能一轮轮空转
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    printf '#!/bin/bash\n: > "$SDC_DETECT_OUT/list.txt"\n' > "$TMP/truncate_fuzz.sh"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 FUZZ=0 FUZZ_CMD="bash $TMP/truncate_fuzz.sh" run_detect 920b full
    [ "$RC" -eq 1 ] || err "名单被清空后应 rc=1，实际 $RC"
    grep -q "^FATAL: list file $OUT/list.txt is empty or missing\$" "$OUT.stdout" || err "缺少名单为空的 FATAL：$(tail -2 "$OUT.stdout")"
    [ ! -d "$OUT/round-0002" ] || err "名单为空时不应再建第 2 轮目录"
}

# ---- 每轮无结论守卫：一整轮没有任何 no-error / failed 窗口（全是 skipped / incomplete）时按准备失败退出 ----
# 不能一轮轮空转，更不能在轮数用完后报 "no SDC"。单项自定义名单加 MAX_ROUNDS=3 只是兜底：没有守卫时
# 脚本会跑满 3 轮并以 rc=0 收尾。名单里另有用例得出结论的轮次不受影响（见 t_killed_run_is_incomplete）。

no_conclusive_fatal() {   # 轮次：控制台应有本轮无结论的 FATAL 行，并指向本轮目录里的第一个 console 文件
    grep -q "^FATAL: no conclusive test results in round $1 (all skipped/incomplete); check the first .console file in $OUT/round-$(printf '%04d' "$1")\$" "$OUT.stdout"
}

t_all_killed_round_fails() {
    # 名单里唯一的用例每次运行都被杀（incomplete）：第 1 轮结束就应 rc=1，不开第 2 轮，也不写结果行
    printf 'sve_a killed\n' > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=3 run_detect 920b
    [ "$RC" -eq 1 ] || err "整轮无结论应 rc=1，实际 $RC（结果行：$(final_line)）"
    no_conclusive_fatal 1 || err "缺少无结论的 FATAL：$(tail -2 "$OUT.stdout")"
    [ -d "$OUT/round-0001" ] || err "第 1 轮目录应保留"
    [ ! -d "$OUT/round-0002" ] || err "无结论时不应开第 2 轮"
    [ -z "$(final_line)" ] || err "无结论时不应写结果行：$(final_line)"
    [ "$(called sve_a)" = 1 ] || err "sve_a 被调用了 $(called sve_a) 次，应为 1 次"
    summary_lines | grep -qE '^1\|custom\|sve_a\|-\|0\|[0-9]+\|incomplete\|0$' || err "第 1 轮的 incomplete 行应保留"
}

t_all_skipped_round_fails() {
    # 整轮都是 skipped 同样算无结论：诚实失败优于一轮轮空转
    printf 'sve_a skip\n' > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=3 run_detect 920b
    [ "$RC" -eq 1 ] || err "整轮 skipped 应 rc=1，实际 $RC（结果行：$(final_line)）"
    no_conclusive_fatal 1 || err "缺少无结论的 FATAL：$(tail -2 "$OUT.stdout")"
    [ ! -d "$OUT/round-0002" ] || err "无结论时不应开第 2 轮"
    [ -z "$(final_line)" ] || err "无结论时不应写结果行：$(final_line)"
    summary_lines | grep -qE '^1\|custom\|sve_a\|-\|0\|[0-9]+\|skipped\|0$' || err "第 1 轮的 skipped 行应保留"
}

t_round_dir_mkdir_fails() {
    # 轮目录建不出来（同名普通文件占位）时按准备失败退出，第 1 轮已经写下的结果保留
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    PRE_CMD='touch "$OUT/round-0002"' LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 run_detect 920b
    [ "$RC" -eq 1 ] || err "轮目录建不出来应 rc=1，实际 $RC"
    grep -q "^FATAL: cannot create round directory $OUT/round-0002\$" "$OUT.stdout" || err "缺少轮目录错误：$(tail -2 "$OUT.stdout")"
    summary_lines | grep -qE '^1\|custom\|sve_a\|-\|0\|[0-9]+\|no-error\|0$' || err "第 1 轮的结果应保留"
}

t_once_single_pass() {
    # --once 只走一遍名单：计数口径和结果行格式与默认相同，只是不开始第 2 轮
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" run_detect 920b --once
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(called sve_a)" = 1 ] || err "--once 应只跑 1 轮，实际调用 $(called sve_a) 次"
    [ "$(final_line)" = "result|no SDC in 1 rounds (fails_total=0)" ] || err "结果行：$(final_line)"
    [ ! -d "$OUT/round-0002" ] || err "--once 不应开第 2 轮"
}

t_once_overrides_max_rounds() {
    # --once 等价于轮数上限 1，优先于环境变量给的更大上限
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=5 run_detect 920b --once
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(called sve_a)" = 1 ] || err "--once 应优先于 MAX_ROUNDS，实际调用 $(called sve_a) 次"
}

t_max_rounds_invalid() {
    # 非法的 MAX_ROUNDS 按准备失败退出；--once 不能绕过校验
    MAX_ROUNDS=abc run_detect 920b --once
    [ "$RC" -eq 1 ] || err "非法 MAX_ROUNDS 应 rc=1，实际 $RC"
    grep -q 'FATAL: .*MAX_ROUNDS must be non-negative integers' "$OUT.stdout" || err "缺少 MAX_ROUNDS 校验提示"
    [ "$(grep -c 'call .* -e ' "$LOG")" = 0 ] || err "校验失败后不应运行用例"
}

t_console_rules_line() {
    # 控制台 Rules 行如实描述循环：全局阈值之外还要说明轮数上限（--once 单轮、MAX_ROUNDS=N 轮）；
    # dry-run 的 Will run 行用同一句话，默认不限轮数。full 模式且 sdc-fuzzing 可用时 List 行说明
    # 生成用例会在第 1 轮之后并入名单，默认模式不带这句。
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    LIST_OVERRIDE="$TMP/one.txt" run_detect 920b --once
    [ "$RC" -eq 0 ] || err "rc=$RC"
    grep -qx 'Rules     : max 60 s per test; stop after 5 total failures; rounds: at most 1 round' "$OUT.stdout" \
        || err "--once 的 Rules 行是：$(report_line Rules)"
    grep -qx "List      : 1 tests ($OUT/list.txt)" "$OUT.stdout" || err "默认模式的 List 行是：$(report_line List)"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=2 run_detect 920b
    grep -qx 'Rules     : max 60 s per test; stop after 5 total failures; rounds: at most 2 rounds' "$OUT.stdout" \
        || err "MAX_ROUNDS=2 的 Rules 行是：$(report_line Rules)"
    run_detect 920b --dry-run
    grep -qx 'Will run  : 8 tests (max 60 s each; stop after 5 total failures; rounds: unlimited (loops until the global threshold or Ctrl-C))' "$OUT.stdout" \
        || err "dry-run 的 Will run 行是：$(report_line Will)"
    LIST_OVERRIDE="$TMP/one.txt" MAX_ROUNDS=1 FUZZ=0 run_detect 920b full
    [ "$RC" -eq 0 ] || err "full 的退出码是 $RC"
    grep -qx "List      : 1 tests ($OUT/list.txt); sdc-fuzzing generated tests join the list after round 1 if generation succeeds" "$OUT.stdout" \
        || err "full 模式的 List 行是：$(report_line List)"
}

t_smoke_loops() {
    # --smoke 同样循环，快档注入不变（窗口 3 秒）。不经 run_detect：它固定注入 SDC_DETECT_WINDOW，
    # 会盖掉 --smoke 自己的默认值，而这里要验证的正是 --smoke 的注入。
    : > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    RC=0
    env SDC_BIN="$TMP/sdcshield" STUB_LOG="$LOG" STUB_LIST="$TMP/list.txt" \
        STUB_ISA="$TMP/isa.txt" STUB_ISA_FAIL=0 STUB_ACT="$TMP/act.txt" STUB_DIR="$TMP" \
        SDC_DETECT_OUT="$OUT" SDC_DETECT_MANIFEST="$TMP/manifest.tsv" \
        SDC_DETECT_FEATURES="asimd sve" SDC_DETECT_LIST_FILE="$TMP/one.txt" \
        SDC_DETECT_MAX_ROUNDS=2 bash "$DETECT" 920b --smoke > "$OUT.stdout" 2>&1 || RC=$?
    [ "$RC" -eq 0 ] || err "rc=$RC"
    [ "$(called sve_a)" = 2 ] || err "--smoke 应跑 2 轮，实际调用 $(called sve_a) 次"
    grep -qE 'call .* -e sve_a -t 3000 ' "$LOG" || err "--smoke 窗口应为 3s：$(grep -m1 'call ' "$LOG")"
}

t_ctrl_c_round2() {
    # 第 1 轮 pass、第 2 轮 hang 时 Ctrl-C：rc=2，第 1 轮的结果保留，结果行带 fails_total 和 rounds=2
    printf 'sve_a pass2hang\n' > "$TMP/act.txt"
    printf 'sve_a\n' > "$TMP/one.txt"
    rm -f "$TMP"/count.*   # pass2hang 按调用次数切换，计数必须从 0 开始（第 1 轮 pass、第 2 轮 hang）
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    ( trap - INT; exec env SDC_BIN="$TMP/sdcshield" STUB_LOG="$LOG" STUB_LIST="$TMP/list.txt" \
        STUB_ISA="$TMP/isa.txt" STUB_ISA_FAIL=0 STUB_ACT="$TMP/act.txt" STUB_DIR="$TMP" \
        SDC_DETECT_MANIFEST="$TMP/manifest.tsv" SDC_DETECT_FEATURES="asimd sve" \
        SDC_DETECT_LIST_FILE="$TMP/one.txt" \
        SDC_DETECT_OUT="$OUT" bash "$DETECT" 920b ) > "$OUT.stdout" 2>&1 &
    local pid=$! i
    # 等第 2 轮的调用真正开始再发 Ctrl-C（最多 10 秒），固定 sleep 在重负载下可能落在第 1 轮
    for i in $(seq 1 100); do
        [ "$(called sve_a)" -ge 2 ] && break
        sleep 0.1
    done
    [ "$(called sve_a)" -ge 2 ] || {
        # 失败路径也要收掉后台脚本：默认无限循环的它一旦成为孤儿，在 EXIT trap 删掉 stub 后会空转
        kill -INT "$pid" 2>/dev/null; sleep 2; kill -KILL "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
        err "10 秒内没有开始第 2 轮"
        return 1
    }
    sleep 1
    kill -INT "$pid"
    RC=0
    wait "$pid" || RC=$?
    [ "$RC" = 2 ] || err "退出码是 $RC，应为 2"
    summary_lines | grep -qE '^1\|custom\|sve_a\|-\|0\|[0-9]+\|no-error\|0$' || err "第1轮行是：$(summary_lines | grep '|sve_a|' | tr '\n' ' ')"
    summary_lines | grep -qE '^2\|custom\|sve_a\|-\|0\|[0-9]+\|incomplete\|0$' || err "第2轮行是：$(summary_lines | grep '|sve_a|' | tr '\n' ' ')"
    [ "$(final_line)" = "result|interrupted (fails_total=0, rounds=2)" ] || err "结果行是：$(final_line)"
    sleep 1
    pgrep -f "$TMP/sdcshield" > /dev/null && err "假的 sdcshield 还在运行"
    return 0
}

t_manifest_matches_sources() {
    python3 "$ROOT/scripts/run/gen_sdc_detect_manifest.py" --check >/dev/null || return 1
}

t_manifest_families() {
    local m="$ROOT/scripts/run/sdc_detect_manifest.tsv" id fam
    for id in flushed_memcpy_neon atomic_simd_128_neon; do
        fam=$(awk -F'\t' -v n="$id" '$1 == n { print $2 }' "$m")
        [ "$fam" = "neon" ] || err "$id 的 family 是 $fam，应为 neon（NEON intrinsic 判据）"
    done
    for id in smi_count mmu_domain_switch numa_affinity_diff prefetch_stride_consistency; do
        fam=$(awk -F'\t' -v n="$id" '$1 == n { print $2 }' "$m")
        [ "$fam" = "nonsimd" ] || err "$id 的 family 是 $fam，应为 nonsimd"
    done
    fam=$(awk -F'\t' -v n="zlib_isal" '$1 == n { print $2 }' "$m")
    [ "$fam" = "zlib" ] || err "zlib_isal 的 family 是 $fam，应为 zlib"
}

check dry_run_lists_order t_dry_run_lists_order
check default_families_per_model t_default_families_per_model
check model_autodetect t_model_autodetect
check no_args_prints_help t_no_args_prints_help
check auto_keyword_autodetects t_auto_keyword_autodetects
check model_explicit_override t_model_explicit_override
check report_counts t_report_counts
check unrunnable_tests_are_excluded t_unrunnable_tests_are_excluded
check fallback_without_list_tests_isa t_fallback_without_list_tests_isa
check report_bin_only_and_mismatch t_report_bin_only_and_mismatch
check combo_table_matches_readme t_combo_table_matches_readme
check default_vs_full_adaptive t_default_vs_full_adaptive
check custom_list_file t_custom_list_file
check custom_list_uppercase_ids t_custom_list_uppercase_ids
check report_ids_empty_sections t_report_ids_empty_sections
check empty_list_fails t_empty_list_fails
check stops_at_global_threshold t_stops_at_global_threshold
check reruns_until_fail_threshold t_reruns_until_fail_threshold
check fail_then_pass_is_recorded t_fail_then_pass_is_recorded
check scattered_failures_accumulate t_scattered_failures_accumulate
check default_threshold_is_five t_default_threshold_is_five
check fails_one_stops_immediately t_fails_one_stops_immediately
check skip_is_recorded t_skip_is_recorded
check killed_run_is_incomplete t_killed_run_is_incomplete
check combo_env_is_passed t_combo_env_is_passed
check ctrl_c_writes_summary t_ctrl_c_writes_summary
check fuzzing_runs_when_not_detected t_fuzzing_runs_when_not_detected
check fuzzing_skipped_when_detected t_fuzzing_skipped_when_detected
check fuzzing_failure_is_reported t_fuzzing_failure_is_reported
check fuzzing_failure_not_counted t_fuzzing_failure_not_counted
check fuzzing_generates_once t_fuzzing_generates_once
check generated_tests_join_next_round t_generated_tests_join_next_round
check generated_tests_respect_limit t_generated_tests_respect_limit
check once_runs_generated_tests_once t_once_runs_generated_tests_once
check fuzzing_skipped_in_package_layout t_fuzzing_skipped_in_package_layout
check cross_round_accumulation t_cross_round_accumulation
check max_rounds_exhaustion t_max_rounds_exhaustion
check empty_list_midrun_fails t_empty_list_midrun_fails
check all_killed_round_fails t_all_killed_round_fails
check all_skipped_round_fails t_all_skipped_round_fails
check round_dir_mkdir_fails t_round_dir_mkdir_fails
check once_single_pass t_once_single_pass
check once_overrides_max_rounds t_once_overrides_max_rounds
check max_rounds_invalid t_max_rounds_invalid
check console_rules_line t_console_rules_line
check smoke_loops t_smoke_loops
check ctrl_c_round2 t_ctrl_c_round2
check manifest_matches_sources t_manifest_matches_sources
check manifest_families t_manifest_families

echo
echo "通过 $PASS 项，失败 $FAILED 项"
[ "$FAILED" -eq 0 ]
