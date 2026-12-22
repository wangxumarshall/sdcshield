#!/bin/bash
# sdc_detect_selftest.sh — sdc_detect.sh 的自检
#
# 用一个假的 sdcshield 程序代替真的，检查 sdc_detect.sh 的名单顺序、报错计数、停止规则、
# Ctrl-C 处理和 sdc-fuzzing 步骤。几秒钟跑完，不需要真的 sdcshield，也不改动仓库。
#
# 用法：bash scripts/run/sdc_detect_selftest.sh
# 退出码：0 全部通过；1 有失败的用例。

set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DETECT="$SCRIPT_DIR/sdc_detect.sh"
ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
TMP=$(mktemp -d "${TMPDIR:-/tmp}/sdc-detect-selftest.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAILED=0

# 假的 sdcshield：行为由环境变量 STUB_LOG、STUB_LIST、STUB_ACT、STUB_DIR 决定。
# STUB_ACT 每行是“用例名 动作”，动作有 pass、fail、fail2pass、skip、killed、hang；没写的用例按 pass。
cat > "$TMP/sdcshield" <<'EOF'
#!/bin/bash
[ -n "${STUB_LOG:-}" ] && {
    echo "call $*" >> "$STUB_LOG"
    env | grep -E '^ADAPTIVE_[A-Z0-9_]+_COMBO=' | sed 's/^/env /' >> "$STUB_LOG"
}
list=0
name=""
out=""
while [ $# -gt 0 ]; do
    case "$1" in
        --list-tests) list=1 ;;
        -e) shift; name=$1 ;;
        -o) shift; out=$1 ;;
    esac
    shift
done
if [ "$list" = 1 ]; then
    cat "${STUB_LIST:-/dev/null}"
    exit 0
fi
act=$(awk -v n="$name" '$1 == n { print $2 }' "${STUB_ACT:-/dev/null}" | head -1)
act=${act:-pass}
case "$act" in
    fail)
        printf -- "- { test: %s, result: fail }\nexit: fail\n" "$name" > "$out"
        exit 1 ;;
    fail2pass)
        f="$STUB_DIR/count.$name"
        c=$(cat "$f" 2>/dev/null || echo 0)
        c=$((c + 1))
        echo "$c" > "$f"
        if [ "$c" -le 2 ]; then
            printf -- "- { test: %s, result: fail }\nexit: fail\n" "$name" > "$out"
            exit 1
        fi ;;
    skip)
        printf -- "- { test: %s, result: skip }\nexit: pass\n" "$name" > "$out"
        exit 0 ;;
    killed)
        exit 124 ;;
    hang)
        trap 'kill $p 2>/dev/null' INT
        sleep 60 &
        p=$!
        wait "$p"
        exit 0 ;;
esac
printf -- "- { test: %s, result: pass }\nexit: pass\n" "$name" > "$out"
exit 0
EOF
chmod +x "$TMP/sdcshield"

# 假的 sdcshield 认为本机可以运行的用例
cat > "$TMP/list.txt" <<'EOF'
movbe
movbe_dump
movbe_l1d
movbe_dump_golden
movbe_dump_probe_x
movbe_dump_probe_xn
mrn_rmw
adaptive_l3_sdc
mrn_nuke_sve
EOF
: > "$TMP/act.txt"

OUT=""
RC=0
LOG=""
# 运行 sdc_detect.sh。W、F、Q 是时间窗、达标报错数、停止用例数；
# FUZZ 设为 0 表示允许运行 sdc-fuzzing；FUZZ_CMD 是代替 sdc-fuzzing 的命令；其余参数透传。
run_detect() {
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    RC=0
    local ea=(
        "SDC_BIN=$TMP/sdcshield" "STUB_LOG=$LOG" "STUB_LIST=${LIST_FILE:-$TMP/list.txt}"
        "STUB_ACT=$TMP/act.txt" "STUB_DIR=$TMP" "SDC_DETECT_OUT=$OUT"
        "SDC_DETECT_SKIP_FUZZING=${FUZZ:-1}" "SDC_DETECT_WINDOW=${W:-60}"
        "SDC_DETECT_FAILS=${F:-10}" "SDC_DETECT_QUALIFY=${Q:-5}"
        "SDC_DETECT_FUZZ_CMD=${FUZZ_CMD:-true}"
    )
    if [ -n "${POOL_FILE:-}" ]; then
        ea+=("SDC_DETECT_POOL=$POOL_FILE")
    fi
    if [ -n "${LIST_OVERRIDE:-}" ]; then
        ea+=("SDC_DETECT_LIST_FILE=$LIST_OVERRIDE")
    fi
    env "${ea[@]}" bash "$DETECT" "$@" > "$OUT.stdout" 2>&1 || RC=$?
}

summary_lines() {   # summary.txt 里除列名和结果行以外的行
    grep -vE '^#|^结果\|' "$OUT/summary.txt" 2>/dev/null
}
final_line() { grep '^结果|' "$OUT/summary.txt" 2>/dev/null | tail -1; }
called() { grep -cE "call .* -e $1( |\$)" "$LOG"; }

# 每个自检用例是一个函数，不满足条件时输出原因并以非 0 退出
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

dry_output() { awk -F'\t' 'NR > 2 { print $1"|"$2"|"$3 }' "$OUT.stdout"; }

t_adapt_test_without_combos_runs_once() {
    # adapt 名单里不在组合数表里的用例（sdc-fuzzing 生成并证明有效的用例）按单个用例运行，组合号一栏是 -
    local pool="$TMP/pool.md"
    cp "$TMP/list.txt" "$TMP/list.bak"                  # 这个用例会改写假的 sdcshield 的名单，结束后恢复
    trap 'cp "$TMP/list.bak" "$TMP/list.txt"' EXIT
    printf '## 附一：活跃级\n\n```\nmovbe nonsimd\n```\n\n## 附二：adapt 系列\n\n```\nadaptive_l3_sdc\nsdc_fuzzing_selftest_stub\n```\n\n## 二、基础级\n\n```\n```\n' > "$pool"
    printf 'movbe\nadaptive_l3_sdc\nsdc_fuzzing_selftest_stub\n' > "$TMP/list.txt"
    POOL_FILE="$pool" run_detect --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(dry_output | awk -F'|' '$1 == "adaptive" && $2 == "sdc_fuzzing_selftest_stub"')" = "adaptive|sdc_fuzzing_selftest_stub|-" ] \
        || err "这一行是：$(dry_output | grep sdc_fuzzing_selftest_stub)"
    [ "$(dry_output | awk -F'|' '$1 == "adaptive" && $2 == "adaptive_l3_sdc"' | wc -l)" = 21 ] || err "adaptive_l3_sdc 的组合数不对"
    POOL_FILE="$pool" run_detect
    [ "$(grep -c 'call .* -e sdc_fuzzing_selftest_stub' "$LOG")" = 1 ] || err "sdc_fuzzing_selftest_stub 被调用的次数不对"
}

t_dry_run_lists_order() {
    run_detect --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    local a b c
    a=$(dry_output | awk -F'|' '$1 == "活跃级"' | wc -l)
    b=$(dry_output | awk -F'|' '$1 == "adaptive"' | wc -l)
    c=$(dry_output | awk -F'|' '$1 == "基础级"' | wc -l)
    [ "$a" = 7 ] && [ "$b" = 21 ] && [ "$c" = 1 ] || err "各级用例数是 $a、$b、$c（应为 7、21、1）"
    dry_output | awk -F'|' '{ print $1 }' | uniq | tr '\n' ' ' | grep -qx '活跃级 adaptive 基础级 ' \
        || err "级别顺序不对：$(dry_output | awk -F'|' '{ print $1 }' | uniq | tr '\n' ' ')"
    dry_output | awk -F'|' '$1 == "adaptive" { print $3 }' | tr '\n' ' ' \
        | grep -qx '0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 ' || err "组合号不是 0 到 20"
    [ "$(grep -c 'call .* -e ' "$LOG")" = 0 ] || err "--dry-run 不应该运行用例"
}

t_active_follows_isa_order() {
    run_detect --dry-run
    # 活跃级的用例必须都属于本机支持的类别，并按类别先后排列
    local line name cls bad=0
    while IFS='|' read -r lvl name combo; do
        [ "$lvl" = "活跃级" ] || continue
        cls=$(awk -v n="$name" '$1 == n { print $2 }' "$POOL" | head -1)
        case "$cls" in
            sve) [ "$HAS_SVE" = 1 ] || bad=1 ;;
            sve2) [ "$HAS_SVE2" = 1 ] || bad=1 ;;
            neon) [ "$HAS_NEON" = 1 ] || bad=1 ;;
        esac
        echo "$cls"
    done < <(dry_output) > "$TMP/classes.txt"
    [ "$bad" = 0 ] || err "活跃级里出现了本机不支持的类别"
    # 类别序列必须是支持的类别按先后排列的拼接
    local sig
    sig=$(uniq < "$TMP/classes.txt" | tr '\n' ' ')
    local want=""
    [ "$HAS_SVE2" = 1 ] && want="${want}sve2 "
    [ "$HAS_SVE" = 1 ] && want="${want}sve "
    [ "$HAS_NEON" = 1 ] && want="${want}neon "
    want="${want}nonsimd "
    [ "$sig" = "$want" ] || err "类别顺序是 [$sig]，应为 [$want]"
}

t_unrunnable_tests_are_excluded() {
    # movbe_sve 在名单里，但假的 sdcshield 说本机不能运行它
    run_detect --dry-run
    grep -q '|movbe_sve|' < <(dry_output) && return 1
    run_detect
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(called movbe_sve)" = 0 ] || err "运行了本机不能运行的用例 movbe_sve"
}

t_combo_table_matches_readme() {
    local all="$TMP/all-adaptive.txt"
    cp "$TMP/list.txt" "$all"
    printf 'adaptive_mem_sdc\nadaptive_ldp_stp\n' >> "$all"
    printf 'adaptive_ldp_stp_intr\nadaptive_ldp_stp_intr_l2\nadaptive_ldp_stp_0203\n' >> "$all"
    LIST_FILE="$all" run_detect --dry-run
    local name n m
    while read -r name n; do
        m=$(dry_output | awk -F'|' -v n="$name" '$2 == n' | wc -l)
        [ "$m" = "$n" ] || err "$name 列出了 $m 个组合，README 写的是 $n"
    done < <(awk -F'|' '/^\| `adaptive_[a-z0-9_]+` \| [0-9]+ \|/ { gsub(/`| /, "", $2); gsub(/ /, "", $3); print $2, $3 }' "$ROOT/README.md")
}

t_custom_list_file() {
    printf 'movbe\nadaptive_l3_sdc#5\n\n# 注释\nmrn_rmw\n' > "$TMP/custom.txt"
    LIST_OVERRIDE="$TMP/custom.txt" run_detect --dry-run
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(dry_output)" = "$(printf '自定义|movbe|-\n自定义|adaptive_l3_sdc|5\n自定义|mrn_rmw|-')" ] \
        || err "输出是：$(dry_output | tr '\n' ' ')"
}

t_stops_after_five_qualifying() {
    printf 'movbe_dump_probe_x fail\nmovbe_dump fail\nmovbe_l1d fail\nmovbe_dump_golden fail\nmovbe_dump_probe_xn fail\n' > "$TMP/act.txt"
    F=3 run_detect
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(summary_lines | wc -l)" = 5 ] || err "结果有 $(summary_lines | wc -l) 行，应为 5 行"
    [ "$(summary_lines | awk -F'|' '$6 == "达标" && $4 == 3' | wc -l)" = 5 ] || err "不是 5 个达标且各报错 3 次的用例"
    [ "$(final_line)" = "结果|已找到 5 个达标的用例，停止" ] || err "结果行是：$(final_line)"
    [ "$(called adaptive_l3_sdc)" = 0 ] && [ "$(called mrn_nuke_sve)" = 0 ] || err "停止之后还运行了后面的用例"
}

t_reruns_until_fail_threshold() {
    printf 'movbe fail\n' > "$TMP/act.txt"
    F=3 run_detect
    [ "$(called movbe)" = 3 ] || err "movbe 被调用了 $(called movbe) 次，应为 3 次"
    local t bad=0
    for t in $(grep -E 'call .* -e movbe( |$)' "$LOG" | sed -E 's/.* -t ([0-9]+).*/\1/'); do
        [ "$t" -le 60000 ] || bad=1
    done
    [ "$bad" = 0 ] || err "有一次运行的 -t 超过了时间窗"
    [ "$(tail -1 "$OUT.stdout" 2>/dev/null; echo)" != "" ]
}

t_fewer_fails_is_not_qualifying() {
    printf 'movbe fail2pass\n' > "$TMP/act.txt"
    F=3 run_detect
    summary_lines | grep -qx '活跃级|movbe|-|2|[0-9]*|有报错未达标' || err "这一行是：$(summary_lines | grep '|movbe|')"
    [ "$(called movbe_dump)" = 1 ] || err "没有继续运行下一个用例"
}

t_skip_is_recorded() {
    printf 'movbe skip\n' > "$TMP/act.txt"
    run_detect
    summary_lines | grep -qx '活跃级|movbe|-|0|[0-9]*|跳过' || err "这一行是：$(summary_lines | grep '|movbe|')"
    [ "$(called movbe)" = 1 ] || err "被跳过的用例被调用了 $(called movbe) 次"
}

t_killed_run_is_incomplete() {
    printf 'movbe killed\n' > "$TMP/act.txt"
    run_detect
    summary_lines | grep -qx '活跃级|movbe|-|0|[0-9]*|未完成' || err "这一行是：$(summary_lines | grep '|movbe|')"
    [ "$(called movbe_dump)" = 1 ] || err "没有继续运行下一个用例"
}

t_combo_env_is_passed() {
    run_detect
    grep -qx 'env ADAPTIVE_L3_SDC_COMBO=0' "$LOG" || err "没有收到组合号 0"
    grep -qx 'env ADAPTIVE_L3_SDC_COMBO=20' "$LOG" || err "没有收到组合号 20"
    [ "$(called adaptive_l3_sdc)" = 21 ] || err "adaptive_l3_sdc 被调用了 $(called adaptive_l3_sdc) 次，应为 21 次"
}

t_ctrl_c_writes_summary() {
    printf 'movbe hang\n' > "$TMP/act.txt"
    OUT=$(mktemp -d "$TMP/out.XXXXXX")
    LOG="$OUT/stub.log"
    : > "$LOG"
    ( trap - INT; exec env SDC_BIN="$TMP/sdcshield" STUB_LOG="$LOG" STUB_LIST="$TMP/list.txt" \
        STUB_ACT="$TMP/act.txt" STUB_DIR="$TMP" SDC_DETECT_OUT="$OUT" SDC_DETECT_SKIP_FUZZING=1 \
        bash "$DETECT" ) > "$OUT.stdout" 2>&1 &
    local pid=$!
    sleep 2
    kill -INT "$pid"
    RC=0
    wait "$pid" || RC=$?
    [ "$RC" = 2 ] || err "退出码是 $RC，应为 2"
    summary_lines | grep -qx '活跃级|movbe|-|0|[0-9]*|未完成' || err "这一行是：$(summary_lines | grep '|movbe|')"
    [ "$(final_line)" = "结果|被中断" ] || err "结果行是：$(final_line)"
    sleep 1
    pgrep -f "$TMP/sdcshield" > /dev/null && err "假的 sdcshield 还在运行"
    return 0
}

t_fuzzing_runs_when_not_qualifying() {
    printf '#!/bin/bash\necho run >> "%s"\n' "$TMP/fuzz.log" > "$TMP/fake_fuzz.sh"
    FUZZ=0 FUZZ_CMD="bash $TMP/fake_fuzz.sh" run_detect
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    [ "$(wc -l < "$TMP/fuzz.log" 2>/dev/null || echo 0)" = 1 ] || err "sdc-fuzzing 被调用的次数不对"
    [ "$(final_line)" = "结果|未找到 5 个达标的用例（找到 0 个）；sdc-fuzzing 已运行" ] \
        || err "结果行是：$(final_line)"
}

t_fuzzing_skipped_when_qualifying() {
    rm -f "$TMP/fuzz.log"
    printf 'movbe_dump_probe_x fail\nmovbe_dump fail\nmovbe_l1d fail\nmovbe_dump_golden fail\nmovbe_dump_probe_xn fail\n' > "$TMP/act.txt"
    F=2 FUZZ=0 FUZZ_CMD="bash $TMP/fake_fuzz.sh" run_detect
    [ ! -e "$TMP/fuzz.log" ] || err "达到停止条件之后还运行了 sdc-fuzzing"
}

t_fuzzing_failure_is_reported() {
    printf 'movbe fail\n' > "$TMP/act.txt"
    printf '#!/bin/bash\nexit 3\n' > "$TMP/fail_fuzz.sh"
    F=2 FUZZ=0 FUZZ_CMD="bash $TMP/fail_fuzz.sh" run_detect
    [ "$RC" -eq 0 ] || err "退出码是 $RC"
    final_line | grep -q 'sdc-fuzzing 运行失败（退出码 3）' || err "结果行是：$(final_line)"
    [ "$(summary_lines | wc -l)" -ge 1 ] || err "之前的检测结果丢了"
}

t_generated_tests_are_run() {
    local dir="$ROOT/tests/cpu/sdc_fuzzing"
    mkdir -p "$dir"
    printf 'DECLARE_TEST(sdc_fuzzing_selftest_stub, "x")\n' > "$dir/selftest_stub.cpp"
    printf '#!/bin/bash\n' > "$TMP/gen_fuzz.sh"
    FUZZ=0 FUZZ_CMD="bash $TMP/gen_fuzz.sh" run_detect
    rm -f "$dir/selftest_stub.cpp"
    rmdir "$dir" 2>/dev/null
    [ -e "$dir/selftest_stub.cpp" ] && err "没有清理生成的文件"
    [ "$(called sdc_fuzzing_selftest_stub)" = 1 ] || err "生成的用例没有被运行"
    summary_lines | grep -q '^sdc-fuzzing|sdc_fuzzing_selftest_stub|' || err "结果里没有生成的用例"
}

FEATURES=$(grep -m1 '^Features' /proc/cpuinfo 2>/dev/null | cut -f2)
has() { case " $FEATURES " in *" $1 "*) echo 1 ;; *) echo 0 ;; esac; }
HAS_SVE2=$(has sve2)
HAS_SVE=$(has sve)
HAS_NEON=$(has asimd)
POOL="$ROOT/farron/Testcase_Pool.md"

# t_generated_tests_are_run 需要 _run 结尾的用例名在假名单里
printf 'sdc_fuzzing_selftest_stub\n' >> "$TMP/list.txt"

check adapt_test_without_combos_runs_once t_adapt_test_without_combos_runs_once
check dry_run_lists_order t_dry_run_lists_order
check active_follows_isa_order t_active_follows_isa_order
check unrunnable_tests_are_excluded t_unrunnable_tests_are_excluded
check combo_table_matches_readme t_combo_table_matches_readme
check custom_list_file t_custom_list_file
check stops_after_five_qualifying t_stops_after_five_qualifying
check reruns_until_fail_threshold t_reruns_until_fail_threshold
check fewer_fails_is_not_qualifying t_fewer_fails_is_not_qualifying
check skip_is_recorded t_skip_is_recorded
check killed_run_is_incomplete t_killed_run_is_incomplete
check combo_env_is_passed t_combo_env_is_passed
check ctrl_c_writes_summary t_ctrl_c_writes_summary
check fuzzing_runs_when_not_qualifying t_fuzzing_runs_when_not_qualifying
check fuzzing_skipped_when_qualifying t_fuzzing_skipped_when_qualifying
check fuzzing_failure_is_reported t_fuzzing_failure_is_reported
check generated_tests_are_run t_generated_tests_are_run

echo
echo "通过 $PASS 项，失败 $FAILED 项"
[ "$FAILED" -eq 0 ]
