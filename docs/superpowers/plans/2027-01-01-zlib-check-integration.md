# zlib_check：把 CPU 142 现场 zlib 复现脚本集成进 SDCShield（2027-01-01）

> **For agentic workers:** 用 `superpowers:executing-plans` 逐 checkbox 执行；本文件是已实现变更的记录与验收口径。

## Goal

把现场诊断报告 `dslog/cpu142_final_diagnosis.md` 引用的零依赖 zlib 复现脚本（反馈报告第六节）集成为 SDCShield 用例 `zlib_check`：level-1 deflate **压缩流逐字节 golden** 比对（现有 `zlib*`/`zfuzz` 只做压缩→解压往返，无压缩流 golden）。要求：

- 默认 **10 秒窗口内复现 SDC**；
- **检出率严格优于原 Python 脚本**：单核 10 s 轮数 > 1682（脚本实测），每轮命中率与脚本同量级（同构载荷）→ 10 s 期望命中 > 192；
- 载荷**复用框架 RNG**（`random32()`），杜绝假随机（不移植 Python MT19937、不内嵌静态载荷表）；
- 删除框架误导性 `(SW bug?)` 文案（报告 T4）。

## Architecture / 落点

- 新文件 `tests/cpu/zlib/zlib_check.cpp`（测试名 `zlib_check`），挂在既有 `zlib_dep` 门控的 `tests_set_base`（`tests/cpu/meson.build` zlib block），无新依赖、无架构守卫（纯 libz，x86-64 同编，增量不破坏参考）。
- `framework/sandstone_run.cpp` `analyze_test_failures()` 的 `All threads failed equally` 提示删去 `(SW bug?)` 字样（控制流不变）。
- 文档：`README.md` 压缩族行、`docs/SDC_TEST_CAPABILITY_MATRIX_CN.md`（压缩 10→11 例 + 2.15 新增条目）。

## Spec / 行为规格

- **载荷**（与脚本同构）：512 词表 `ident_%04x_%05x`（16 字符，后 5 位十六进制 = `random32() % (1<<20)`），50000 个 token 由 `random32() & 511` 抽取、空格连接 = **849999 字节**。框架 RNG，`-s` 可重放。
- **压缩语义**对齐 Python `zlib.compress(data, 1)`：zlib 窗口 **15**（非 gzip 15+16）、memLevel 8、`Z_DEFAULT_STRATEGY`、level 1。
- **golden** init 算一次；双自检：① `deflateReset` 复用流复现 fresh-init golden 逐字节；② `inflate(golden)` 还原输入（`Z_STREAM_END` + 长度 + memcmp）。任一失败 `report_fail_msg`（init 期污染也是 SDC 证据，不 SKIP）。
- **worker**：每线程一个 `z_stream`（`deflateInit2` 一次）+ thread_local 输出缓冲（`compressBound+64`，复用）；`TEST_LOOP(test, 1)` 每轮 `deflateReset → deflate(Z_FINISH) → 长度比对 → memcmp`。热路径不 inflate/不随机/不打日志。
- **失败冷路径**（`[[gnu::cold, noreturn]]`）：全流扫描算 xor 直方图 / 翻转方向(0→1/1→0/mixed + up/down 位计数) / offset-mod-8 直方图 / 差异字节数 / 首差异偏移 / 轮次，一条 `log_error` 紧凑输出，再交 `memcmp_or_fail`（无 formatter 版）出框架标准 dump；长度不等走前缀指纹 + `report_fail_msg`。**不用 formatter 重载**（非 NDEBUG 构建经 `assert(test_formatter)` 在通过路径每轮调两次，污染热路径）。
- **声明**：`.desired_duration = 10000`、`.fracture_loop_count = -1`（禁 fracture，满窗连续，规避 T5 碎片化）、`.quality_level = TEST_QUALITY_PROD`、`group_compression`；无 knob（level 固定 1）、无 `arm64_requires`。

## Global Constraints

- 复用框架 RNG，禁自建 PRNG / 静态载荷表（随机性门禁 R1/R3）。
- 字节级 golden、零容差；热路径指令序列不变，诊断只在冷分支。
- x86-64 非回归：纯 libz 共享路径，增量新增。
- 4 空格无 tab；`@test @b zlib_check` 与 DECLARE_TEST 一致；零新增警告。
- 提交 `git commit -s`（`wangxumarshall <wangxumarshall@qq.com>`），尾行 Signed-off-by，无 Co-Authored-By；线性历史推特性分支。

## 10 秒复现 + 检出率论证

- 单轮 = 849999 B level-1 deflate ≈ 4–6 ms，位于框架内层循环时长约束 [1 ms, 300 ms]。
- 相对脚本增益：C++ 紧循环 + `deflateReset` 复用流（省每轮 ~260 KiB 状态 alloc/free）+ thread_local 缓冲复用 + 无 Python 对象分配 → 10 s 轮数 R > 1682。每轮命中率由同构载荷决定（~11.4%）→ 期望命中 R×11.4% > 192。
- 余量：11.4%/轮时首错期望 ~9 轮（<0.1 s）；1600+ 轮零命中概率 ≈ 10⁻⁸⁴；即使退化到 0.81%/轮也 ≈ 2×10⁻⁶。
- 多核默认每 CPU 一 worker 各跑满 10 s；定点复现 `taskset -c <cpu> … -e zlib_check -n 1`。

## 验证门（全实跑）

```bash
# 构建（worktree 新目录）：复用父仓 openssl/openblas install 软链 + 仓内 tarball 建 sleef/isa-l/acl
./scripts/bootstrap.sh
# 1. 默认 10 s 满窗 + 轮数门槛：loop-count 必须 > 1682
taskset -c 0 ./builddir/sdcshield -e zlib_check -n 1 -o /tmp/zlib_check.yaml
grep -m1 'loop-count' /tmp/zlib_check.yaml
# 2. 快回归 / -t 覆盖 / -s 重放
./builddir/sdcshield -e zlib_check -n 1 -t 1000
./builddir/sdcshield -e zlib_check -n 1 -t 1000 -s <seed>   # 两次同 seed 均 pass
# 3. 标准回归
./builddir/sdcshield -e zstd19 -t 2000 -n 1                 # exit: pass
# 4. 列表
./builddir/sdcshield --quality=-1 --list-tests | grep zlib_check
# 5. 门禁
python3 scripts/check-arm64-requires.py
python3 scripts/gha/check-randomization.py origin/main HEAD
./.github/scripts/check-no-tabs.sh origin/main HEAD
grep -rn "(SW bug?)" --include='*.cpp' --include='*.h' .    # 应为空
```

- **失败冷路径自验**（本地一次性临时改，验完删除、重编确认干净）：init 自检后临时 `golden[golden_size/2] ^= 0x08` → 应输出 xor `0x8`/方向 0→1/offset%8 对应桶 + 框架 dump，且日志无 `(SW bug?)`；长度分支临时令比较长度 ≠ golden → 走长度分支不误 pass。

## 诚实边界

- 同源 golden 盲区（T3）：golden 由同一 libz 路径生成，确定性偏差不可见，与现场脚本一致，不声称消除。
- init 若在故障核上算 golden 被污染：inflate 自检拦多数；漏过则全 worker 同偏移同 XOR 失败（`All threads failed equally`，已无 `(SW bug?)`），指纹用于区分共享 golden 污染 vs 多核同貌故障。
- 轮数门槛 1682 的对照基准来自现场 Kunpeng 950 Python 实测；异构健康机对比量级，最终"优于脚本"应在同型号现场节点复测确认。
- 系统 libz 版本：golden 运行时生成，版本升级只影响轮速/命中率，不误报。
