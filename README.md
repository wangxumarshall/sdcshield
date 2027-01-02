# SDCShield

SDCShield is an open-source project designed to identify defects and bugs in ARM CPUs derived from Intel's OpenDCDiag (ARM64 port). It consists of a set of tests built around a sophisticated CPU testing framework, licensed under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE) for full derivation and upstream provenance.

SDCShield 专攻**静默数据损坏（SDC, Silent Data Corruption）**——计算不崩溃、但产出错误比特的缺陷。检测原理：向目标计算单元（FMA、SIMD、压缩、SVD、crypto）施加高强压测，再与预计算的 golden 值做**字节级比对**（错一比特即 FAIL，无容差）。本项目由 agent 全流程自动化开发与检视（见下节）。

## 质量保障：Agent 全流程自动化

SDCShield 的检测结论必须可信，因此仓库把「质量保障」做成贯穿开发—检视—CI—发布的全流程自动化体系，总体架构：

![Agent 全流程自动化总体架构](docs/build-deploy-pr-ci/agent-full-automation.png)

四层机制（工程细节见「质量保障与 CI 基础设施」一节）：

1. **PR 检视-修复闭环（六阶段）**——push 到特性分支自动开 PR；五路检视：四个外部 SaaS bot（Codex / CodeRabbit / PR-Agent / Greptile）+ 本地无头 claude 对抗检视；`scripts/pr_loop.py` 驱动 Status → Wait → Collect → subagent 批判性处置（逐条拒绝或修复并说明）→ 修复提交触发新一轮检视 → 循环至 READY_TO_MERGE → merge。合入政策（2026-11-13 红线反转）：夜间 pipeline merge 门对引擎修复 PR 六门槛全过自动 squash merge，docs-only PR 走快道（`WIP:` 标题前缀 = 草稿闸）；用户非 docs PR 永不自动 merge、由维护者合入；自动 resolve review threads 仍禁止。
2. **无人值守任务闭环（task-loop）**——main CI 红 / main 增量审查 / 会话 / issue 统一进入 `agent-task` 队列，headless agent 修复后开 PR，走同一条检视闭环；引擎修复 PR 由夜间 pipeline merge 门自动 squash merge，用户非 docs PR 由人工合入（`scripts/task_loop.py`）。
3. **CI 哨兵与发布闸门**——每日 cron 在 15 个 openEuler 版本容器内全量构建 + 全用例 × 全参数验证（`multi-os-verify.yml`）；PR 级 lint / DCO / 随机性门禁 / 多版本构建；发布链 `release-all.sh` 以 15 × `RESULT: PASS` 为硬闸。
4. **安全与稳定性扫描**——CodeQL / Gitleaks / osv-scanner / zizmor（每周全量 + PR 增量）；ASan+UBSan 夜巡；本地 15 镜像 × 29 条严格选项矩阵（`scripts/lts-stability/`）。

架构设计、PR 状态机与分阶段路线图见 [agent-full-automation.md](docs/build-deploy-pr-ci/agent-full-automation.md)（[中文版](docs/build-deploy-pr-ci/agent-full-automation_CN.md)）、[PR 检视-修复闭环手册](docs/build-deploy-pr-ci/pr-loop.md)、[task-loop 手册](docs/build-deploy-pr-ci/task-loop.md)。

## 一行命令检测 CPU SDC

**源码树（推荐）**：

```bash
bash scripts/run/sdc_detect.sh 920
```

**预构建二进制**（CI built、本地 `built/`、现场 tarball 三种发布包都携带 `sdc_detect.sh` 与 `sdc_detect_manifest.tsv`；进入目录见下节「直接运行预构建二进制」）：

```bash
./run-sdcshield.sh detect 920        # 或 ./sdc_detect.sh 920
```

不带型号时按 `/proc/cpuinfo` Features 自动识别：含 `sme`→920f，含 `sve2`→950，含 `sve`→920b，否则 920；显式型号优先。

| 型号 | 默认类别（不带 full） | full |
|---|---|---|
| `920` | NEON + eigen | 该型号支持的全部编译用例 + adaptive 组合 + sdc-fuzzing |
| `920b` | SVE + zlib（zlib/zstd/zfuzz） | 同上 |
| `920f` | SVE2 + SVE + SME | 同上 |
| `950` | SVE2 + SVE + zlib | 同上 |

`bash scripts/run/sdc_detect.sh <920|920b|920f|950|auto> [full] [--dry-run] [--smoke] [--once] [透传参数…]`（不传参数或 `-h` 打印英文帮助，列出全部参数和用法）：

| 项 | 说明 |
|---|---|
| `<型号>` | 920 / 920b / 920f / 950 / auto；省略或写 `auto` 时自动识别（需至少带一个其他参数；完全不传参数打印帮助） |
| `full` | 该型号支持的全部编译用例（含 SKIP 质量级别）+ adaptive 318 组合展开 + sdc-fuzzing（第 1 轮末尾生成一次，生成的用例并入名单） |
| 不带 full | 只跑该型号默认类别，`quality != SKIP`，不展开 adaptive |
| `--dry-run` | 只打印报告（源码/二进制来源计数与差集）和将要运行的用例，不运行 |
| `--smoke` | 快速自检：每个类别最多 2 个用例，每个最多 3 秒，全局阈值 2 次，跳过 sdc-fuzzing；同样循环，只跑一遍要再加 `--once` |
| `--once` | 名单只跑一遍就退出，计数规则与默认相同（等同于 `SDC_DETECT_MAX_ROUNDS=1`，优先于该环境变量） |
| 透传参数 | 原样交给 sdcshield（如 `--cpuset 0-47`） |
| `SDC_BIN` | 显式指定二进制；默认依次发现随包 `sdcshield`、`./builddir/sdcshield`、`./builddir-gcc/sdcshield`，找不到即报错并给出构建提示 |
| 产物 | 结果目录 `sdc-detect-<日期时间>/`：每轮一个子目录 `round-NNNN/`，放该轮的 yaml 和控制台输出；顶层 `summary.txt` 每个用例每轮一行，`report.txt` 记录型号/模式与来源计数，`report-ids.txt` 记录差集完整列表 |
| 停止 | 全部用例累计报错 5 次即自动停止并保留现场；否则一轮接一轮循环，默认不限轮数。Ctrl-C 随时停止，已经得到的结果保留 |

**用例来源**：源码全量来自 `scripts/run/sdc_detect_manifest.tsv`（由 `scripts/run/gen_sdc_detect_manifest.py` 扫描 `DECLARE_TEST` 生成；新增用例后构建/打包会自动刷新，脚本按清单动态选例，无需改脚本）；二进制全量来自 `sdcshield --list-tests-isa`。执行集取两者交集，再按型号能力、类别和 `--list-tests` 本机可运行性筛选。报告会列出 “Source-only”（源码有/二进制无）、“Binary-only”（二进制有/源码无）和 “Requires-mismatch”（requires 不一致）的用例。

**停止规则**（所有模式相同）：按名单顺序跑完一遍算一轮，没有达到停止条件就一轮接一轮循环，默认不限轮数。
每个用例最多运行 300 秒；用例一报错，这次运行就结束，记 1 次报错，然后立刻重新运行它，直到它不再报错或 300 秒用完，再按名单前进。
每次报错都计入同一个全局累计（跨用例、跨轮次相加，`skipped` 和 `incomplete` 不计）；累计到 5 次时整个流程立刻停止，现场全部保留。
`full` 模式在第 1 轮末尾运行一次 sdc-fuzzing，生成的用例立即运行一遍并并入名单参加后续轮次；随包环境没有 sdc-fuzzing 时自动跳过并说明。

> **注意：旧的“单用例达标”判据已经废弃。** 以前是“单个用例 300 秒内报错 10 次算达标，找到 5 个达标用例才停”，现在是“全部用例累计报错 5 次即停，否则无限循环”。
> `SDC_DETECT_FAILS` 的含义已经变成全局阈值，`SDC_DETECT_QUALIFY` 仍可设置但被忽略，没有任何参数能恢复旧判据；依赖“跑完一遍就退出”的脚本请改用 `--once`。

**结果判读**：顶层 `summary.txt` 跨轮累计追加，每个用例每轮一行，列依次是 `round|level|test|combo|fails|seconds|verdict|total`（轮次、级别、用例名、组合号、本窗口报错次数、用时秒数、结论、写入时的全局累计）。结论（verdict）：

| 结论（verdict） | 含义 |
|---|---|
| `failed` | 这个用例在本轮窗口内报过错（`fails` 是报错次数），已经计入全局累计 |
| `no-error` | 运行期间没有报错 |
| `skipped` | 用例在这台机器上不能运行 |
| `incomplete` | 运行被中途结束，没有得出结论 |

`summary.txt` 最后一行 `result|…` 是整个流程的总结，有三种：

- `result|SDC detected: <N> failures in <R> rounds (last: <用例> round <轮次>)`：全局累计达到阈值（默认 5 次），流程停止。
- `result|no SDC in <R> rounds (fails_total=<K>)`：`--once` 或 `SDC_DETECT_MAX_ROUNDS` 走完，累计报错 `<K>` 次，没有达到阈值。
- `result|interrupted (fails_total=<K>, rounds=<R>)`：被 Ctrl-C 中断，已有结果保留。

`no SDC` 只表示全局累计没有达到阈值：`fails_total` 可能大于 0，退出码 0 不代表没有报错，要看控制台的 `FAIL #` 行和 `total` 列。

长期驻留时结果目录会随轮数持续增长（每次运行各留一份 yaml 和控制台输出，用例报错后重跑会多出份数），需要自己留意磁盘占用。

报错说明用例的结果与对照值不一致。它是不是处理器的问题，还要进一步确认，方法见 `docs/deliverable/test-report.md`。
检出后的定位可以用 `bash scripts/run/run_sdc_campaign.sh`（自动失败分类和逐核定位）。

**不用脚本运行**：`./builddir/sdcshield` 不加参数时运行默认级别的全部用例，不区分先后，也不按上面的规则停止。

ARM64 重放 AES 日志时，将完整的 `AES:…` 传给 `-s`。新日志含 66 位十六进制数，末尾的 `01` 标记 worker 派生版本。当前版本也支持旧日志的 64 位格式。

### 在线模式：应用运行期间用 FARRON 检测

应用运行期间，由 FARRON 定期在可靠的核上运行检测用例，发现缺陷核后把它从可靠核的名单里去掉：

```bash
cp farron/farron.conf.example farron/farron.conf   # 第一次使用时执行，然后按机器修改
python3 farron/farron.py run --dry-run             # 先试运行：读取温度和内核日志，不运行测试
python3 farron/farron.py run                       # 正式运行，按 Ctrl-C 停止
```

`farron.conf` 里通常要改的几项：

| 配置项 | 含义 |
|---|---|
| `known_faulty` | 已经确认有缺陷的核，用空格分开；应用不会再使用这些核 |
| `temp_source` | 温度来源：`ipmi`（用 `ipmitool` 读 BMC）或 `tz`（读操作系统的温度文件） |
| `ipmi_sensors` | 一般不用填。启动时 FARRON 会自动识别 CPU 温度传感器，并把识别到的名字打印出来。识别不到时，把 `sudo ipmitool sensor list` 里要读取的传感器名字写在这里，用逗号分开 |
| `adapt_enabled` | 用离线检测运行过 adaptive 系列之后，设为 `false`，免得重复运行 |

用 `ipmi` 时，把 sudo 口令放在环境变量 `FARRON_SUDO_PASSWORD` 里，不要写进配置文件。
一轮巡逻没有检出 SDC，并且这台机器的 OS 日志和内核日志里的 panic 记录达到 2 条（`generate_min_panics`）时，
FARRON 会调用 sdc-fuzzing 生成新的用例。生成的用例先做检出测试（在全部核上最多运行 5 分钟，统计报错次数），
5 分钟内报错 3 次或更多的用例被写进 adapt 名单，并在下一轮巡逻里运行；没有达到的用例不会运行。
读不到温度时 FARRON 不会运行任何测试。可靠的核的名单写在 `farron/state/reliable_pool.txt`，
应用可以用它设置进程允许使用的核。完整的用法见 `farron/README.md`。

## 一键最大程度激发 SDC（7×24 战役总入口）

```bash
sudo bash scripts/sdc-excite-reproduce/excite.sh          # 一键上线 7×24 战役
bash  scripts/sdc-excite-reproduce/excite.sh --smoke      # 只预检+冒烟（无需 root）
bash  scripts/sdc-excite-reproduce/excite.sh --status     # 只读巡检
sudo bash scripts/sdc-excite-reproduce/excite.sh --stop   # 停止（保留断点）
```

**更激进（单模式深驻留）**：追加 `--max-test-loop-count=10`（自动模式默认 40，控制种子随机生成的频次）：

```bash
./builddir/sdcshield --quality=0 -T forever -t 60s --max-test-loop-count=10 -Y -F -o sdc-$(date +%m%d-%H%M).yaml
```

run 模式需 root（sudo）、幂等可重入（已安装/活跃服务自动跳过，`state.json` 断点保留）；`SDC_BIN` 指定二进制，`SMOKE_TIMEOUT_S` 覆盖冒烟门上限（默认 2400 秒，慢板机器可调大）。链路：预检（fail-loud + L0 冒烟门）→ systemd 单元 → sdc-monitor 联锁 → 战役冒烟门（不过不上线）→ L1-L5 状态机战役（冷机代表集 → 谱系扫档 → 多样性轮转 → 专项轮换 di/dt·热·NUMA → 深驻留，事件取证 + 断点续跑）；M2 事件栈按 [运维手册](docs/sdc-excite-reproduce/operations-runbook.md) 拉起（`-h` 看完整帮助）。

SDC 激励/复现战役（M0–M5）的机侧运维细分脚本同在 `scripts/sdc-excite-reproduce/`：`status.sh` 只读巡检（9 服务 / 战役进度 / M2 事件流 / 电压频率 / SEL / 磁盘 / 告警，即 `--status`）、`start.sh` 直接启动（跳过预检与冒烟门）、`stop.sh` 停止（保留断点，即 `--stop`）——完整运维流程（9 服务、BLACK 恢复、演练排期、巡检模板）亦见[运维手册](docs/sdc-excite-reproduce/operations-runbook.md)。

**四工具路由**：

| 场景 | 命令 |
|---|---|
| 离线检测（按芯片型号 920/920b/920f/950 选类别；full 含 adaptive 组合与 sdc-fuzzing；全部用例累计报错 5 次即停，否则按轮循环，`--once` 只跑一遍） | `bash scripts/run/sdc_detect.sh <型号> [full]` |
| 逐核定位扫描（core×test 矩阵 + 失败确认复测） | `bash scripts/run/sdc-run.sh scan [--cores all\|0-31\|…] [--tests …] [--t 10s] [--par 32]` |
| 24h 自包含定位（自动失败分类 + 逐核二分） | `bash scripts/run/run_sdc_campaign.sh` |
| 7×24 最大激发（工程化战役 + 事件闭环） | `sudo bash scripts/sdc-excite-reproduce/excite.sh` |

## 快速开始

两条入口，按需选一。

### 直接运行预构建二进制（不想编译）

`third-party/rpms/` 聚合了三个 git 子模块，按 openEuler 大版本分仓，覆盖各 LTS/SP 版本的预构建二进制：

| 子模块目录 | 覆盖版本 |
|---|---|
| [`third-party/rpms/openEuler-20.03/`](https://github.com/wangxumarshall/sdcshield-rpm-20.03.git) | 20.03 LTS / SP1–SP4 |
| [`third-party/rpms/openEuler-22.03/`](https://github.com/wangxumarshall/sdcshield-rpm-22.03.git) | 22.03 LTS / SP1–SP4 |
| [`third-party/rpms/openEuler-24.03/`](https://github.com/wangxumarshall/sdcshield-rpm-24.03.git) | 24.03 LTS / SP1–SP4（SP3 = 基准版本） |

预构建二进制（git 08c37be3，2026-09-12 构建）含 221 个 PROD 用例——少于源码构建（本构建 PROD 全量 651；`libclang_rt.builtins.a` 在场的严格源码上界 653——含 `crt_builtins{,_sve}` 2 个 PROD；均随源码演进）。差值归因：82 个系镜像未含的 vendored 计算库测试组（ipsec 70 + openssl 3 + openblas 5 + sleef 2 + acl 2），其余 348 个系 2026-09-12 以来源码树演进新增；用例计数口径见「用例质量分级」。

> **旧二进制判读警示**：2026-09-12 预构建二进制是 eigen 满核假阳修复（2026-10-24）**之前**的构建——其上 `eigen_svd_double`/`eigen_sparse` 的满核 FAIL 按旧口径判读为已知 ULP 级良性抖动（`-n 1` 复跑通过即可），不升级为 SDC 嫌疑；"满核挂 = SDC 嫌疑"的判读规则仅适用于含修复的构建。用旧二进制跑 24h 战役脚本须显式恢复旧白名单（含修复的源码构建不需要、也不应设置）：
>
> ```bash
> SDC=third-party/rpms/openEuler-24.03/openEuler-24.03LTS_SP3/built/run-sdcshield.sh \
> KNOWN_FLAKY="eigen_svd_double eigen_sparse" bash scripts/run/run_sdc_campaign.sh
> ```

```bash
git clone --recurse-submodules <repo-url>   # 含子模块
cd third-party/rpms/openEuler-24.03/openEuler-24.03LTS_SP3/built
./run-sdcshield.sh --list-tests            # 自动设 LD_LIBRARY_PATH=./libs
./run-sdcshield.sh --quality=0 -T forever -t 60s -Y -F                # 检出 SDC 后停止
./run-sdcshield.sh --quality=0 -T forever -t 60s -Y -ignore-timeout   # 检出后继续跑
./run-sdcshield.sh -T forever -t 600s -Y -e "eigen_svd*" -e "eigen_gemm*" -e "fma*" -e "zstd*" -e "zlib*" # 定向子集，检出率低于全套件轮转（eigen 默认固定维度 300；需要旧内存自适应压测档时加 --auto-mdim）
./run-sdcshield.sh -t 60s -n 1 -e zstd19 # 单线程确定性口径（见「运行测试」）
```

> **SP 必须与目标机一致**：SP3 的 `glibc-devel` 携带 `Requires: glibc = <sp3-N>`，装错 SP 触发受保护 `glibc` 降级死结；`install-deps.sh` 以 `.os-version` 标记在安装前拦截。

**从 CI 下载**：每次 [Multi-OS Verify](.github/workflows/multi-os-verify.yml) 运行（每日 cron + 手动触发）为 15 个 SP 各产出自包含 tarball（`built-<series>-<sp>` artifact，保留 90 天；`gh run download <run-id> --name built-24.03-LTS-SP3`），解包后用法同上。要**永久保存**某次构建：手动触发时勾选 `publish_release`，15 个 tarball 上传为 GitHub Release 资产（详见 [multi-version-build-deploy.md §6.2.1](docs/build-deploy-pr-ci/multi-version-build-deploy.md)）。

### 从源码构建

```bash
# openEuler 24.03（基准平台）依赖；Ubuntu/Fedora 见 docs/build-deploy-pr-ci/offline-build-dependencies.md
sudo dnf install -y meson ninja-build gcc g++ cmake boost-devel zlib-devel libzstd-devel gtest-devel
# 新环境一键入口（aarch64 推荐；本地自闭环，零外部下载）:
./scripts/bootstrap.sh                   # 5 依赖（仓内 tarball 现场构建）+ meson setup + 构建 + vendored 硬校验门
#   门判据（缺一 exit 1）: build.ninja 含各 third-party 路径 / ldd 无动态 libcrypto.so /
#   openblas_/sleef_/acl_gemm/isal_ 测试族在册——「构建绿」≠「用上了 third-party」，门负责区分
#   （install/ 不入 git；meson 的 vendored 探测是 setup 期一次性裁决，bootstrap 对已配置 builddir
#    自动 --reconfigure 破缓存；系统无 meson 时自动改用仓内 third-party/meson/meson-0.59.4）
# 等价手动序列（幂等，install/ 已存在则秒过；pocketfft 无需此步）:
./third-party/openssl/build.sh           # → install/lib/libcrypto.a（SSL 测试默认启用）
./third-party/openblas/build.sh          # → install/lib/libopenblas.a（openblas_{d,s,z,c}gemm + openblas_lu）
./third-party/sleef/build.sh             # → install/lib/libsleef.a（sleef_neon / sleef_sve）
./third-party/isa-l/build.sh             # → install/lib/libisal.a（zlib_isal + isal_crc*）
./third-party/acl/build.sh               # → install/lib/libarm_compute-core.a（acl_gemm NEGEMM + fisttp_arm；NEON runtime core 目标，v23.02）
# third-party/arm-opt/（Arm Optimized Routines）无需构建：随仓库直接携带
#   include/mathlib.h + stringlib.h 与 lib/libmathlib.a + libstringlib.a
#   （静态链入，aor_math / aor_string / cbw_arm 三测试；不 vendored .so——
#   22.03 SP4 无 libmathlib.so 且动态链入会带进 GLIBC_2.38 版本需求）
PKG_CONFIG_PATH=./third-party/eigen5 meson setup builddir --buildtype=release
./scripts/build.sh
./builddir/sdcshield --list-tests        # 列出默认 PROD 用例——数量随芯片能力过滤（见「测试用例与检测能力」）
```

> **为什么不装 `libisa-l-devel`**：vendored isa-l 优先于系统包（探测 `third-party/isa-l/install/lib/libisal.a`）；新环境不装系统包反而更干净——vendored 是唯一来源，杜绝版本漂移。装了也无妨：`install/` 在场时优先级仍归 vendored。

> **openEuler 22.03/20.03 宿主机直编**（GCC 10 的 libstdc++ 缺 `<barrier>` 等 C++23 符号）：meson 会用 `cpp.has_header('barrier')` 探测并自动注入 `framework/compat/` 的 polyfill（与容器构建同一套注入，24.03+ 不注入、构建结果不变）；旧编译器不支持 `gnu++23`，setup 时显式指定 `-Dcpp_std=gnu++20` 即可：
>
> ```bash
> PKG_CONFIG_PATH=./third-party/eigen5 meson setup builddir --buildtype=release -Dcpp_std=gnu++20
> ./scripts/build.sh
> ```
>
> 完整的多版本/SP 验证仍走容器路径（`./container-build.sh 22.03 SP3`），两者互不影响。
>
> 构建统一走 `./scripts/build.sh`：默认 `-j` = `nproc`/2（共享服务器保护），`SDC_BUILD_JOBS` 可覆盖（见 `scripts/build.sh` 头注释）。ARM64 要求 Eigen 5.0+（系统 3.3.x 在 GCC 12+ 编译失败）；仓库自带 `third-party/eigen5/`（5.0.1），aarch64 直接 `include_directories` 指向它、无需系统安装，`PKG_CONFIG_PATH` 仅为兼容 x86 路径保留。
>
> 五个 `build.sh` 均可选：任一 `install/` 缺失时 meson 打提示并跳过对应测试组或回退系统库（isa-l 缺失回退系统 `libisal`，两者皆无才剔除 `isal_*`；acl 缺失时 `acl_gemm`/`fisttp_arm` 不构建，SVE 变体不受影响）——不阻断构建。选型依据（向量 FMA GEMM > 哈希/加密 > 压缩 > SVE 超越函数）见 [SDC_RESEARCH_for_SDCShield-负载设计.md](docs/paper/SDC_RESEARCH_for_SDCShield-负载设计.md)（31 篇文献综合）。
>
> **clang/BiSheng 工具链（HPC 节点）**：BiSheng clang 5.2.0（LLVM 19.1.7，HPCKit）`source <HPCKit>/setvars.sh`、`export TMPDIR=/tmp` 后 meson/ninja 照常；额外启用 SME 测试 `sme_za_tileview_arm`（`-march=armv9-a+sve+sme+sme-f64f64`，gcc 无该支持时探测剔除、不阻断），运行期 HWCAP2_SME + SVL 几何双门控、不满足诚实 SKIP，运行需 HPCKit 环境（libc++ 在 LD_LIBRARY_PATH）。cn23154（HiSilicon 0xd22，608 核）实测 2026-09-28：默认 quality 320 用例，`zstd19 -t 2000 -n 1` 回归 pass。

## 离线与多版本构建

离线工具在 `scripts/offline-build/`。单机原生路径（`download-deps.sh`/`install-deps.sh`/`build.sh`，`.os-version` 强制版本匹配）只支持 **24.03**（`_common.sh` 基线硬编码，对 22.03/20.03 误报）；22.03/20.03 必须走容器路径（D）。

```bash
cd scripts/offline-build/
# A. 下载 RPM 树（有网机，与目标机同 SP）
./download-deps.sh                     # 当前 SP 一版 → ./sdcshield-rpms/
./download-all-versions.sh             # 全 LTS/SP，对 24.03 SP3 基准取同名包集交集
./supplement-20.03-gcc10.sh all         # 20.03 专用：补 gcc-10 工具集 + meson 0.59（20.03 自带 gcc-7）
# B. 离线装依赖（目标机，无网）→ 传对应 SP 的 RPM 目录，版本会被核对
./install-deps.sh ../../third-party/rpms/openEuler-24.03/openEuler-24.03LTS_SP3
# C. 目标机原生构建（依赖已装，仅 24.03）
./build.sh                              # meson + ninja + 冒烟（zstd19 -n 1）
# D. 按版本容器构建（免主机安装；源码只读挂载）—— 22.03/20.03 必走此路
./container-build.sh 24.03 SP3          # → build-out/openEuler-24.03LTS_SP3/sdcshield
./container-build.sh 22.03 SP3          # 注入 -DOPENEULER_22_03 + C++23 polyfill
./container-build.sh 20.03 SP4          # gcc-toolset-10 + 仓内 vendored meson 0.59.4
# E. 打包到对应版本 built/ 目录
./package-built-artifacts.sh 24.03 SP3
# F. 纯净容器验证（仅挂 built/，验证可直接运行）
./verify-built-pristine.sh 24.03 SP3        # 全量；eigen 类 -n 1
./verify-built-pristine.sh 24.03 SP3 smoke  # 快：--list-tests + zstd19
# G. 构建容器内跑全量用例
./run-full-tests.sh 24.03 SP3 [build]
```

> **22.03 / 20.03 适配仅在容器内**：旧工具链（gcc-10、meson 0.59/0.54、binutils 2.34）缺 C++20/23 特性。`container-build.sh` 只读挂载源码树，在可丢弃副本上注入 polyfill、版本宏与 CXXFLAGS（历史上的 sed 补丁已全部收敛到源码/meson option，容器内对源码副本零修改）；ACL 按容器 glibc 自动处置。CI workflow 对 22.03 另传 `-Denable_acl=disabled`——host 源码不动，x86/24.03 参考路径不受影响。

完整依赖与排坑见 [offline-build-dependencies.md](docs/build-deploy-pr-ci/offline-build-dependencies.md)。

### 多版本一键构建与部署（15 个 OS 版本）

`./scripts/offline-build/build-all.sh --all --full --jobs 3` 一次构建全 15 版本（20.03/22.03/24.03 × LTS+SP1~SP4），以纯净容器 full 验证为发布闸门（期望 `PASS: 15`）；`package-release.sh <series> <sp>` 产出 ~20MB 现场 tarball（`run.sh` 自动检测 OS、校验 sha256，`run.sh full` 两段式全核满载、4 个数值敏感测试 `-n 1` 补跑）。一键全流程 `release-all.sh` 是 agent/CI 首选入口：五阶段幂等，check 阶段 **15 × `RESULT: PASS` 且 0 FAIL** 硬闸、不过绝不推送、在 `main` 上拒绝运行；`--skip-base` 跳过 base 拉取。设计与手册见 [multi-version-build-deploy.md](docs/build-deploy-pr-ci/multi-version-build-deploy.md)（设计）、[multi-version-build-deploy-usermanual.md](docs/build-deploy-pr-ci/multi-version-build-deploy-usermanual.md)（用户手册）、[scripts/offline-build/README.md](scripts/offline-build/README.md)。

## 质量保障与 CI 基础设施

SDCShield 的检测结论必须可信，因此仓库把「质量保障」做成贯穿开发—检视—CI—发布的全流程自动化体系，总体架构：

![Agent 全流程自动化总体架构](docs/build-deploy-pr-ci/agent-full-automation.png)

四层机制（工程细节见下文各小节）：

1. **PR 检视-修复闭环（六阶段，绝不自动 merge）**——push 到特性分支自动开 PR；五路检视：四个外部 SaaS bot（Codex / CodeRabbit / PR-Agent / Greptile）+ 本地无头 claude 对抗检视；`scripts/pr_loop.py` 驱动 Status → Wait → Collect → subagent 批判性处置（逐条拒绝或修复并说明）→ 修复提交触发新一轮检视 → 循环至 READY_TO_MERGE → **人工 merge**。合入权永远在维护者手中。
2. **无人值守任务闭环（task-loop）**——main CI 红 / main 增量审查 / 会话 / issue 统一进入 `agent-task` 队列，headless agent 修复后开 PR，走同一条检视闭环，最终仍由人工 merge（`scripts/task_loop.py`）。
3. **CI 哨兵与发布闸门**——每日 cron 在 15 个 openEuler 版本容器内全量构建 + 全用例 × 全参数验证（`multi-os-verify.yml`）；PR 级 lint / DCO / 随机性门禁 / 多版本构建；发布链 `release-all.sh` 以 15 × `RESULT: PASS` 为硬闸。
4. **安全与稳定性扫描**——CodeQL / Gitleaks / osv-scanner / zizmor（每周全量 + PR 增量）；ASan+UBSan 夜巡；本地 15 镜像 × 29 条严格选项矩阵（`scripts/lts-stability/`）。

架构设计、PR 状态机与分阶段路线图见 [agent-full-automation.md](docs/build-deploy-pr-ci/agent-full-automation.md)、[PR 检视-修复闭环手册](docs/build-deploy-pr-ci/pr-loop.md)、[task-loop 手册](docs/build-deploy-pr-ci/task-loop.md)。

### GitHub Actions 每日多 OS 自动验证（`.github/workflows/multi-os-verify.yml`）

CI 哨兵（与上节 `release-all.sh` 发布链路互补）：每天 UTC 04:00（北京时间 12:00）自动触发 + 手动 `workflow_dispatch`；15 个镜像 × 15 job 并行（openEuler 20.03/22.03/24.03 × LTS+SP1~SP4，运行在 `ubuntu-24.04-arm` 托管 aarch64 runner 的 ghcr.io 构建镜像内）。每 job 构建后由 `scripts/gha/verify-params.py` 做全量用例 × 全量参数功能测试（`--quality=-1` 全覆盖、`-n 1/4/8` 三档、openblas `mdim` 扫谱、selftests 正负集），`benchmark.sh` 采跨 OS 基准，`report` job 汇总 15 份结果成「用例 × 版本」矩阵。零执行与全 skip 两层判定：任一阶段连一条结果记录都没有即按失败处理，不静默放过坏门；`all-quality` 阶段允许只有 skip 记录的通过（仍需 `seeds>0` 证据），并发档与 `mdim` 档要求至少 1 个 `pass`（全 skip 判 FAIL）。镜像需先推到 `ghcr.io/wangxumarshall/sdcshield-offline`。详见 [multi-version-build-deploy.md](docs/build-deploy-pr-ci/multi-version-build-deploy.md) 与 [scripts/gha/README.md](scripts/gha/README.md)。

### PR CI 门禁、安全扫描与基准趋势

PR（`pr.yaml`，arm64-only）：lint（tabs/codespell/actionlint）→ 新增代码随机性门禁（`scripts/gha/check-randomization.py`：diff 新增的 `tests/**.cpp` 中自建不可重放 RNG（`mt19937`/`random_device`/`rand()`）为 R1 error，必须改用框架 RNG（种子统一管理、失败可精确重放）；固定 pattern 大表为 R2/R3 warning，`R3-justified:` 注释豁免；diff 扫描本身失败按 exit 3 loudly 报错）→ git 历史/DCO（机器提交豁免）→ `build-cpu`（GCC-arm64：构建 + unittests + selftests + quick 全量跑，结果矩阵入 PR summary）与 `multi-version` 角落三（20.03-LTS/22.03-SP3/24.03-SP3）并行。安全（`security.yaml` + `codeql.yaml`，每周全量 + PR 增量）：zizmor / gitleaks / osv-scanner / CodeQL cpp；`sanitizer.yaml` 每日 UTC 18:43 做 ASan+UBSan 夜巡；`auto-pr.yml` 特性分支首次 push 自动开 PR。基准趋势：每日 cron 的 `benchmark.tsv` 经 github-action-benchmark 推 gh-pages 分支，出跨 commit 趋势图 + 150% 回归告警（观测期不硬门）。网页侧操作清单见 [ci-web-operations.md](docs/build-deploy-pr-ci/ci-web-operations.md)。

### 代码检视机器人（PR 自动检视，聚焦 SDC 激发）

五路检视：四个外部 SaaS（codex、CodeRabbit、PR-Agent、Greptile——配置 `AGENTS.md`、`.coderabbit.yaml`、`.pr_agent.toml`、`.greptile/`，均内嵌 SDC 激发专属检视要点）+ 第 5 个**本地无头 claude 对抗检视**（`scripts/pr_local_review.py`，无需 GitHub 使能）。`bot-coverage.yml` 做非阻塞覆盖度校验：有界轮询四个外部 bot，结果写入 step summary 并评论告警，**恒 exit 0、绝不阻塞合并**。四个外部 bot 均已生效（Greptile 2026-10-13 授权，PR #238 首次实测产出检视）。生效核查方法、Greptile 安装记录与 SDC 检视要点汇总见 [pr-review-bots.md](docs/build-deploy-pr-ci/pr-review-bots.md)；五 bot 检视-修复闭环全流程见 [PR 检视-修复闭环手册](docs/build-deploy-pr-ci/pr-loop.md)。

### task-loop：无人值守任务闭环（issue 驱动开发闭环）

`scripts/task_loop.py`（统一任务编排引擎，`ci_triage.py` 的泛化后继；2026-11-13 起调度为 nightly pipeline——cron `0 23` 拉起 `pipeline` 子命令，23:00–09:00 窗口三泳道并行 + merge 门 + 09:00 软停，audit 与第 5 bot 检视折进 pipeline，`@reboot` 落窗自愈，部署 runbook 见 task-loop.md §3.1）：四类触发源——main 分支 CI 红 run、main 增量对抗审查、会话 enqueue（`/dev-loop`）、GitHub 手建 issue——统一进入 `agent-task` 队列，headless agent 在独立 worktree 里修复/实现 → push `fix|feat/issue-<N>` 分支 → 自开 PR（`Closes #N`）→ 复用 pr-loop 五 bot 检视闭环 → READY_TO_MERGE 过 merge 门：引擎 PR 六门槛全过自动 squash merge，用户非 docs PR 由人合入。标签协议/泳道槽位/熔断/kill switch 等运维细节见 [task-loop.md](docs/build-deploy-pr-ci/task-loop.md)（前代手册见 [ci-triage.md](docs/build-deploy-pr-ci/ci-triage.md)，历史保留）。

### 15 镜像全严格选项稳定性验证（`scripts/lts-stability/`）

本地 podman 上的最严格验证入口（GHA 日报的本地超集）：15 镜像 × 29 条严格选项矩阵 × 全部测试用例（含 `--quality=-1` SKIP 级、三 RNG 引擎、cpuset 跨 NUMA、全部 `-O` 旋钮、selftests、`--on-crash=context` 等）。每镜像容器内原生构建全功能二进制后跑严格矩阵，全部 15 PASS 才 exit 0——2026-09-17 全链路实测 **15/15 PASS**（过程中发现并修复 8 个跨版本软件 bug）。用法与设计见 [scripts/lts-stability/README.md](scripts/lts-stability/README.md)。

## Vendored 计算库（third-party/，SDC 负载扩展）

仓库 vendor 了高优化度计算库作为 SDC 压测负载（2026-09-15 起）——文献结论（见 [SDC_RESEARCH_for_SDCShield-负载设计.md](docs/paper/SDC_RESEARCH_for_SDCShield-负载设计.md)，31 篇论文综合）：高度优化的第三方库等价于人工写好的数据流型 FU 饱和序列，向量 FMA/GEMM 是第一大 SDC 源。每个目录保留上游官方 tag tarball 溯源，`build.sh` 幂等构建到 `install/`；缺席时的优雅降级见「从源码构建」。

| 目录 | 内容 | 产出 | 测试 |
|---|---|---|---|
| `third-party/openssl/` | OpenSSL 3.5.0 | 静态 `libcrypto.a` | `openssl_sha`（SHA-2）+ `openssl_sha3`（SHA-3/SHAKE Keccak）+ `openssl_sm3sm4`（国密 SM3 摘要 + SM4-CBC 加解密往返）+ 70 个 `ipsec_*`（46 NEON + 24 SVE 移植变体，默认启用） |
| `third-party/openblas/` | OpenBLAS 0.3.29（TSV110 内核，单线程 + USE_LOCKING=1） | 静态 `libopenblas.a` | `openblas_dgemm` / `openblas_sgemm` / `openblas_zgemm` / `openblas_cgemm`（NEON FMA 微内核，每迭代 copy/compute/verify）+ `openblas_lu`（LAPACK dgesv 主元分解） |
| `third-party/sleef/` | SLEEF 3.9.0（TLFLOAT=OFF） | 静态 `libsleef.a` | `sleef_neon`（NEON 多项式 FMA 链：sin/cos/exp/log double+float × u10/u35 双精度档 + asin/atan/cbrt/log10/sinh/tanh/pow 函数族，足迹旋钮 `-O sleef_neon.nelems=N`）；`sleef_sve`（SVE 变体，double+float × u10/u35，**需 SVE 硬件**——无 SVE 的机器如鲲鹏 920 干净 skip：`CpuNotSupported`） |
| `third-party/pocketfft/` | pocketfft C 版（BSD-3，头文件+源码直接入库，无需 build.sh） | 编入测试库 | `pocketfft_fft`（位反转抽取重排 + 旋转因子 FMA 蝶形链） |
| `third-party/isa-l/` | Intel isa-l 2.32.1（BSD-3，Makefile.unx 路径，aarch64 无需 autoconf/nasm） | 静态 `libisal.a` | `zlib_isal`（igzip deflate/inflate 往返，aarch64 汇编内核）；10 个 `isal_crc*`（NEON pmull CRC16/32/64）。`install/` 缺失时**回退系统 `libisal`**（openssl 式两级 gate） |

OpenBLAS 单线程（`USE_THREAD=0`）是刻意设计：库内多线程引入非确定性归约顺序（假阳性）；`USE_LOCKING=1` 让"每核一 worker"并发调 `cblas_*gemm` 时内部 packing 缓冲池不互踩（实测无锁 8 线程即出错配、加锁后 128 核 30s 零错配），锁只保护缓冲表元数据、不改计算结果。

### OpenSSL SHA（`openssl_sha`，默认构建）

`openssl_sha` 经 OpenSSL 计算 SHA-256/384/512 与 golden 比对。默认 `ssl_link_type=dynamic`，优先 vendored OpenSSL（`third-party/openssl/`），`install/` 缺失回退系统 `libcrypto`，两者皆无则跳过 SSL 测试；构建方法见「从源码构建」。

| `ssl_link_type` | 行为 |
|---|---|
| `dynamic`（默认）| 优先 vendored OpenSSL，回退系统 `libcrypto`，构建期动态链接 |
| `static` | 同上，链接静态 `libcrypto` |
| `loaded` | 运行期 `dlopen()` 加载 `libcrypto` |
| `none` | 禁用 OpenSSL；无 `openssl_sha` |

**全核压测终验**（实测 8806/8806 迭代全 pass，2026-09-15，鲲鹏 920 128 核）：

```bash
./builddir/sdcshield -e openblas_dgemm,openblas_sgemm,openblas_zgemm,sleef_neon,zlib_isal,pocketfft_fft,openssl_sha -t 30000
```

**GEMM 尺寸/形态扫谱**：`-O <testid>.mdim=N`（默认内存自适应，并受单次调用时间预算约束——全核下一次 GEMM/LU 不到 1 s，`-t` 窗口按次检查；显式 N 可扫 L1D→L2→LLC→DRAM→NUMA 工作集）+ `.transab=0..3`（NN/NT/TN/TT packing 相位）+ `.beta_permille`（β≠0 命中 C 读改写路径）——参数语义、合法域与两个易错点见「Test knob」总表。

**每测试每档工作集足迹**（每线程 scratch = 3 矩阵；矩阵字节数 = mdim² × 元素宽度）：

| 档位 | dgemm (double) | sgemm (float) | cgemm (complex float) | zgemm (complex double) | cache 域 |
|---|---|---|---|---|---|
| `mdim=64` | 32KB/矩阵 | 16KB | 32KB | 64KB | L1D |
| `mdim=256` | 512KB | 256KB | 512KB | 1MB | L2 |
| `mdim=512` | 2MB | 1MB | 2MB | 4MB | LLC |
| `mdim=1024` | 8MB | 4MB | 8MB | 16MB | DRAM |
| `mdim=2048` | 32MB | 16MB | 32MB | 64MB | DRAM/远端 NUMA |
| `mdim=4096` | 128MB | 64MB | 128MB | 256MB | 大页/NUMA 交错 |

（cgemm 元素 = 交错 (re,im) float 对 = 8 字节；zgemm = complex double = 16 字节。）

**全核内存预算表**（scratch 合计 = 3 矩阵 × 核数；选档前先对照主机内存）：

| 核数 | dgemm@1024 | dgemm@4096 | sgemm@4096 | cgemm@4096 | zgemm@4096 |
|---|---|---|---|---|---|
| 128 核 | ~3GB | ~49GB | ~25GB | ~49GB | ~98GB |
| 512 核 | ~13GB | ~197GB | ~98GB | ~197GB | ~393GB |
| 2048 核 | ~50GB | ~786GB | ~393GB | ~786GB | ~1.6TB |

（zgemm 内存紧张时推荐档 **512**；内存不足时 OOM 走 `report_fail_msg` fail-loudly，不是静默或崩溃。）

**推荐战役模式**：

```bash
# 模式 A：谱系扫档（cache 域逐层压测；openblas 单独跑避免混跑 cache 污染）
for m in 64 256 512 1024; do
  ./builddir/sdcshield -O openblas_dgemm.mdim=$m -O openblas_sgemm.mdim=$m \
    -O openblas_zgemm.mdim=$m -e openblas_dgemm,openblas_sgemm,openblas_zgemm -t 15m
done

# 模式 B：混合套件（多样性 = 检出率；默认档 = 内存自适应 × 单次调用时间预算，与全部其他测试同跑）
./builddir/sdcshield -e openblas_dgemm,openblas_sgemm,openblas_zgemm,zstd19,sleef_neon,zlib_isal,pocketfft_fft,openssl_sha -t 30m

# 模式 C：大矩阵深压（大内存主机；4096 档单迭代分钟级，必要时 -n 限并发控内存）
./builddir/sdcshield -O openblas_dgemm.mdim=4096 -e openblas_dgemm -t 2h

# 模式 E：单命令 knob 全谱（每个 -O 只作用于它前缀的测试，无前缀匹配的按默认参数跑
#         ——多样性轮 + 参数扫谱二合一；eigen 无 -O 时默认固定 300，加 --auto-mdim 恢复自适应）
./builddir/sdcshield \
    -e openblas_dgemm,openblas_sgemm,openblas_zgemm,openblas_lu,sleef_neon,pocketfft_fft,zlib_isal,eigen_svd_cdouble_sve,ipsec_aes128_cbc_hmac_sha1_sse \
    -O openblas_dgemm.mdim=1024 -O openblas_dgemm.transab=1 -O openblas_dgemm.beta_permille=500 \
    -O openblas_lu.n=1024 -O sleef_neon.nelems=16384 -O pocketfft_fft.n=6144 -O zlib_isal.level=2 \
    -t 30m
```

**模式 D：全谱战役脚本 `scripts/run/run_sdc_spectrum.sh`**——把 A/B/C 与全部 test knob 合并为一条命令的两阶段战役：阶段 1 谱系广域扫（GEMM 尺寸谱 + 形态谱、SLEEF 足迹谱、FFT 因子谱（pow2/Bluestein 质数/混合 radix）、压缩 level 谱、加密/哈希全家族 + 混合多样性轮）；阶段 2 深驻留（`--max-test-loop-count=0` 关闭 fracturing，固定 seed 持续运行）。时长经 `SWEEP_TIME`/`DWELL_TIME` 覆盖，日志按阶段/档位存 `./sdc_spectrum_<时间戳>/`。

```bash
bash scripts/run/run_sdc_spectrum.sh                    # 默认：15m/档扫谱 + 2h 深驻留
SWEEP_TIME=30s DWELL_TIME=1m bash scripts/run/run_sdc_spectrum.sh   # 冒烟（约 10 分钟）
```

**模式 F：24h+ 压测执行器 `scripts/run/run_sdc_campaign.sh`**——把模式 D 扩展为 24h+ 持续测试（持续高频测试比快照式多数量级地抓出缺陷）：P1 全量广域扫 → P2 文献优先级加权 soak → P3 固定 seed 深驻留 → P4×N 循环（随机序重扫 + NUMA 拓扑/并发档轮换）。全程 ipmitool/EDAC/SEL 环境监测，fail-continue + 自动失败分类（known_benign_ulp / full_core_only / transient / sdc_suspect）+ 可复现嫌疑自动逐核二分（CORE179 式定位），`.done` 阶段标记断点续跑：

```bash
nohup setsid bash scripts/run/run_sdc_campaign.sh > campaign.log 2>&1 &   # 24h+ 正式
SMOKE=1 bash scripts/run/run_sdc_campaign.sh                            # 冒烟（~10min）
```

**模式 0：单板机器扫描 `scripts/run/sdc_machine_scan.sh`**——压测战役第 0 步，新单板可直接复用：一次性采集 DMI/BMC 传感器/SEL/NUMA/RAS/软件栈，产出 `capabilities.env` 能力开关，自动标记硬件异常（SEL 周期故障、无本地内存 node、无 SVE/cpufreq 等），战役参数据此适配：

```bash
SUDO_PW=<密码> bash scripts/run/sdc_machine_scan.sh          # root 全量模式
bash scripts/run/sdc_machine_scan.sh                         # 无 root 降级模式
```

模式选择依据：CORE179 探针证明 store→reload 的 cache-domain 与跨线模式是触发判别条件（模式 A 逐层覆盖）；文献共识"负载多样性即检出率"（模式 B/D）；大矩阵档把分块 GEMM 推进 DRAM 与 NUMA 远端域（模式 C）；固定 seed 长驻留提升单模式统计采样深度（模式 F）。mdim>256 档在固定时间窗内迭代数按 mdim³ 骤减——统计采样请加长 `-t`。

## 测试用例与检测能力

ARM64 的 `vmcore_repro` 五项用例覆盖混合位宽 qspinlock、模拟调度队列及真实 Linux 内核调用。使用 `--full-log` 可查看锁交棒次数、实体父链遍历深度和实际跨 NUMA 迁移次数。内核压力用例为 BETA。运行参数、错误签名和验证条件原载检测审查与修复记录 `docs/reports/2026-12-04-vmcore-repro-audit.md`（已随 `fbb84c2b` 清理出库，git 历史 `fbb84c2b^` 可取回）。

### ARM64 spec 策略与默认用例集（2026-10-27 起）

默认测试集在**选择期**按每个用例声明的 `arm64_requires` 与 `arm64_min_vl_bits`（`framework/sandstone.h`）过滤，只保留芯片能执行的用例——默认用例数 **host-dependent**（SVE1 主机当前 565 PROD；无 SVE 鲲鹏 920 当前 458 PROD——各主机 `--quality=0`/`--quality=-1` 口径与全部带日期实测、merge 审计链原载用例计数台账 `docs/evidence/test-count-ledger.md`（已随 `fbb84c2b` 清理出库，git 历史 `fbb84c2b^` 可取回））。默认测试集在**选择期**按每个用例声明的 `arm64_requires` 与 `arm64_min_vl_bits`（`framework/sandstone.h`）过滤，只保留芯片能执行的用例——默认用例数 **host-dependent**：SVE1 主机实测 565 PROD（2026-11-03 merge 复核；`--quality=0` 675、`--quality=-1` 683；= main `#472` 迁移/增量 + feat/eigen-sve-unification +12 SVE eigen − bidiag）；无 SVE 鲲鹏 920 **主机 2026-11-17 实测 458 PROD（`--quality=0` 566、`--quality=-1` 570，含 111 迁移用例（`arm0102_*` 基础 10 项 2026-11-03 退役）+ 7 arm_add 新探针 + 14 个 _neon 变体 + 9 个 633 cache 族新测试的口径，vendored 5 库 install/ 全在位——依赖缺位会相应减对应测试组；eigen SVE 分支 12 新 + 退役 bidiag 与 SVE2 配套 14 全部 `ARM64_REQUIRES_SVE/SVE2` 门控，无 SVE 主机净变化 0；完整时序链见「用例质量分级」footnote）**。PR #814 merge 后（L3_cache_920 统一目录 + FP64/L3 家族 + 退役 main 侧 neon_*/cache 重复件与 4 件 FP64 复制体）本机（firestorm, no-SVE）2026-11-18 实测 **521 PROD / 630 q0 / 634 q-1**（= 458 基础上 + L3_cache_920 目录净增 62 + fmov_train 对 2；0102 主机 2026-11-18 晚实测 522/631/635，host-dependent 以各机实测为准；完整时序链见「用例质量分级」footnote）。0102 主机 2026-11-20 实测 **527 PROD / 636 q0 / 640 q-1**（= 522/631/635 + loop_check_m 1（`f0a9bead`）+ fmov_train 3+3 对 2（`4abbf197`）+ fmov_train L2/L3 驻留对 2（`13e0b5d8`，512 KiB 驻留域 + DSB SY + 三参照校验负空间臂，全核 192×30min×2 件 0-fail 验证）——三档逐项可拼接）。同日追加 `fmov_train_droop` 1（core 轨瞬态 droop 激发结构：8 并行依赖链 FMA 爆发 + gap + 母版配方 chunk 交替，burst/chunk/gap 三 knob 相位扫描，故障机欠压 SDC 的常压复刻臂）→ 0102 主机实测 **528 PROD / 637 q0 / 641 q-1**。11-21 追加 11-04/05 磁盘 WIP 入库：ma_l2evict 三件套 + ma_src_overl2 判别格（+4 PROD，两阶段验证全过、判读 A 落定）与 barrier_after_lock_store_neon_2（BETA，+1 仅 q0/q-1 口径）→ 0102 主机实测 **532 PROD / 642 q0 / 646 q-1**。11-21 追加 `fmov_train_gdroop_{ldr_str,ldp_stp}` 对（+2 PROD，全核同步全局 droop 激发——全核降压谱系勘定后的复刻臂：进程内 sense-reversal barrier 让全部 worker 锁步走 stall→同步 FMA 阶跃→母版配方 chunk，每核逐轮 golden 校验；健康机全核 10min×2 件 0-fail 验证）→ 0102 主机实测 **534 PROD / 644 q0 / 648 q-1**。同日追加 `fmov_train_gdroop_{ldr_str,ldp_stp}_intr` 对（+2 PROD，intrinsics 建造版——fp64_dump 极简 asm 范式：跨堆链全 NEON intrinsics + 零指令寄存器类 pin（两次塌缩实录：无 pin 时 GCC 把往返降级为同文件 lane 搬运），与 asm 版构成编码判别对）→ 0102 主机实测 **536 PROD / 646 q0 / 650 q-1**。11-24 新建 `tests/cpu/fmov/` 目录（346 套件 SIMDFPLoadStoreMemLoopCpy 谱系入库：`ldp_stp_cpy_{p08,p13,p05,p06}` 四探针——P08 纯对拷无 ALU 基线 / P13 双源 LDP + EXT #8 跨通道（L2 3×128KB）/ P05 双向乒乓×100 轮换 ALU（2×64KB 随机）/ P06 其 5a_a5 数据平面判别对（同码不同数据），后变址 LDP/STP asm 钉死 + 标量金身（check-scalar-golden 门实证，p06 填充与引擎金身 constprop 克隆两度抓获自动向量化后根治）+ `adaptive_ldp_stp` 54 组合自适应引擎（种类 ldp/stp 对式 > ldr/str 单式 × 装载 2-4 链式 × 存储 2-4 temp→junk*→dst 永远最后 × 中间负载 alurot/ext/copy——本批四种消费者，shm 墙钟锚点/verify 轮转/covfile/combat-test 双模式复刻 adaptive_mem_sdc 骨架，verify 模式 54/54 金身覆盖实证），+5 PROD）→ 0102 主机实测 **541 PROD / 651 q0 / 655 q-1**（三档同增 +5）。11-25 追加五用例的 **intrinsics 建造版孪生**（`*_intr`，SDC 认知修正：检测真实相关面 = 编译器自然生成负载——冠军 fp64_dump 仅 1 行 asm、eigen/O3 触发为证；intr 臂 = field-relevant 主臂、asm 臂 = 编码受控研究臂，构成 fmov_train_gdroop_ldp_stp ↔ _intr 谱系的编码判别对）：`ldp_stp_cpy_{p08,p13,p05,p06}_intr`（零 asm，vld1q/vst1q/vextq_u64 全编译器自由编码，标量金身与 asm 版逐字相同，p05/p06_intr 逐指令一致；p08_intr 载冠军交替方向骨架——asm 版为单调扫，此差异是双臂 A/B 判读的已知变量）+ `adaptive_ldp_stp_intr`（27 组合引擎——砍 kind 轴（intrinsic 不选编码），COPY 组合死装载改受检 xor 累加器激活，shm/env 前缀独立；intr 臂独立静态库加 `-fno-tree-loop-distribute-patterns`——实测单调与交替方向拷贝循环均被 GCC 折叠成 `bl memcpy`，与既有 28 件 memcpy 舰队重复，flag 后为真实逐元素火车）+5 PROD）→ 0102 主机实测 **546 PROD / 656 q0 / 660 q-1**（三档同增 +5）。11-25 再追加 **L2 驻留对照组**（`*_intr_l2`，用户指令：容量性跳过 L1、驻留 L2 的对照——footprint 数学基于 0102 实测 L1D 64KB/核、L2 512KB/核）：`ldp_stp_cpy_p08_intr_l2`（2×128KB 纯拷贝，单缓冲 2×L1D、热集 256KB 干净驻 L2；归一 diff 仅尺寸常数实证单变量）、`ldp_stp_cpy_{p05,p06}_intr_l2`（work 2×128KB 乒乓，轮内活动集 256KB 脱开 64KB 骑墙；金身/fold 语义同族，p06 为 5a_a5 判别对）、`adaptive_ldp_stp_intr_l2`（27 组合引擎 128KB/缓冲——全组合容量跳 L1，热集沿数量轴梯度 512KB(l2s2 压 L2 边界)→1MB(l4s4 落 L3)，驻留×数量轴有意纠缠并如实记录；shm/env/reap 前缀 `_L2` 与三既有引擎隔离）+4 PROD）→ 0102 主机实测 **550 PROD / 660 q0 / 664 q-1**（三档同增 +4）。11-25 再追加**冠军底盘的 ALU 多源化扩展对**（`neon_rot_ldr_at_top_rowmajor_fp64_dup{2,3}`，用户指令"轮换 ALU 每次算两/三次相同的数据"）：0102 最有效探针 fp64_dump 底盘逐项不变（scratch 死 ldr/双源 asm ldr/交替 sweep），**新轴 = 同一 (a,b) 源对被算 N 次**——轮换槽位 (i+k)%4 实现（字面同运算重复会被 GCC CSE 折叠成一次，轮换槽位是"轮换 ALU 算同一数据"的可实现形式），每计算各落一 str（dst 永远最后），**全部 N 个结果缓冲都与各自金身比对**（计算冗余即被测轴，每次重复都是证人）；金身标量化（超越父本同单元金身：NaN-free 消毒继承 + 零规范化新增，check-scalar-golden 门）；objdump 反 CSE 门实证 dup2=16/dup3=12 条 FP 计算点独立在位 +2 PROD）→ 0102 主机实测 **552 PROD / 662 q0 / 666 q-1**（三档同增 +2）。11-25 再追加**写侧快检测器探针族**（`neon_rot_ldr_at_top_rowmajor_{strfwd,waw2str,dstr4}`，为另一台 copy 形慢检测器机 6h/1 次的缺陷推导：四慢检测器唯一不变量 = copy+写后读 → 写侧通路假设 → 三放大器骑整数冠军底盘）：`strfwd` = asm 钉死同址 str→ldr 背靠背 + 转发窗内逐元素寄存器即时比对（写数据面+读回面）；`waw2str` = asm 钉死同址双值 str;str（store-buffer WAW 序探针，第二写必须胜出；第一写数据面不可观测为已知边界）；`dstr4` = asm 钉死四连背靠背同值 str 到四目的地（写发射密度/SB 占用放大，全四证人比对）。**目标机运行协议**：`git clone https://github.com/wangxumarshall/sdcshield.git && cd sdcshield && git checkout feat/migrate-opendcdiag-tests && PKG_CONFIG_PATH=./third-party/eigen5 meson setup builddir --buildtype=release && ./scripts/build.sh`（全新克隆先跑 `./third-party/{openssl,openblas,sleef,isa-l,acl}/build.sh` 装本地依赖）；三探针各跑独立窗（建议每件 ≥2-6h，全核或含嫌疑核掩码）：`./builddir/sdcshield -e neon_rot_ldr_at_top_rowmajor_strfwd -t 36000000 -o strfwd.log -q`（waw2str/dstr4 同法）；任一 fail 消息自带 A/B/G/E/X 十六进制签名与 idx/sweep 上下文——哪个探针先打中即指认写侧子机制（转发窗/序/密度），把消息原文回传即可继续推导 +3 PROD）→ 0102 主机实测 **555 PROD / 665 q0 / 669 q-1**（三档同增 +3）。11-26 新建 `tests/cpu/L2_cache/` 目录——**写侧快检测器三探针的 L2 恒等直通三档族**（用户双指令：①补 memcpy 元素——三母本 store 的是 rot4(a,b) 计算值而非加载值，load-return→store-data 直通路径（0102 LSU load-return 谱系的写侧镜像）未被覆盖；②输入块大小是耦合轴，>64KB、<512KB 驻 L2）：`neon_rot_ldr_at_top_rowmajor_{strfwd,waw2str,dstr4}_l2_{128k,256k,512k}` 九档，底盘换恒等直通（单/双源 asm ldr 直挂 store 收尾，数据面零 ALU——objdump 门九档实证），几何移植 loop_check_m/memcpy_l2_cache_size 输入方法（固定档位块 128/256/512KB（=8192/16384/32768×16B）+ window=2×块每 sweep 随机 64B 对齐共享偏移滑移 + memset_random 全窗随机 + 0x5A 目的地污染=丢失写检测面）：`strfwd_l2` = 源值即金身收进转发窗（窗内逐元素比对，无金身缓冲）；`waw2str_l2` = 双源两值同址双写（第二源必须胜出，金身=src2 窗口的 memcmp(dst,src) 范式，0x5A 污染新增母本不可见的第二写丢失面）；`dstr4_l2` = 四连写四证人（金身=src 窗口 memcmp×4）。档位热集如实记录（0102 参照 L1D 64KB/L2 512KB）：strfwd 触碰 2×档（256KB 干净驻/512KB 恰容量/1MB 超容）、waw2str 3×档（384KB=loop_check_m 计算相热集/768KB/1.5MB 超容）、dstr4 5×档（640KB/1.25MB/2.5MB，512k 档分配 5MB/核全核约 960MB）——档位=输入块尺寸（用户耦合轴），多缓冲高档自逐出是如实披露的压力几何。**L2 档目标机运行**：九档逐件独立窗 `./builddir/sdcshield -e neon_rot_ldr_at_top_rowmajor_strfwd_l2_128k -t 36000000`（此构建 -e 为精确名匹配，其余八档同法）。提交链如实记录：0aac7de8 首交 strfwd 三档时因两会话并行写入混入两种底盘（128k 恒等+256k/512k 计算，提交信息与 128k 内容不符），bbb92a40 修正统一恒等路线，0addfb79/27cf89e1 补 waw2str/dstr4 两族（+9 PROD）→ 0102 主机实测 **564 PROD / 674 q0 / 678 q-1**（三档同增 +9）。11-26 续建 **rowmajor 冠军子族 L2 计算底盘三档族**（batch 1，用户指令：misc 全目录 L2 扩展、分批执行——第一批 rowmajor 子族 16 母本；底盘保持=读侧 179 配方即被测对象，与恒等直通族构成"底盘×块尺寸"判别格）：`{rowmajor,rowmajor_dump,rowmajor_fp64_dump,rowmajor_dualcmp,rowmajor_fp64_dup2,rowmajor_fp64_dup3,rowmajor_str3_checkall,rowmajor_scalar64}_l2_{128k,256k,512k}` 八母本×三档 24 件——几何移植统一模板（WIN=2×块、每 sweep 随机 64B 共享偏移滑移、0x5A 污染被检块区、金身全窗计算+切片 memcmp；scalar64 8B 元素计数翻倍、对齐粒度 8 元素；dump 族记录格式新增 window_off 字段=档族自有格式；fp64_dump 冷路径 slice dump 单次失败文件 768KB/1.5MB/3MB 披露；dup3/str3_checkall 六缓冲热集 768KB~3MB 披露）；非 GPS 八母本完成（GPS 标签族 byte_off 16 位上限在 256k 档溢出——32 位重设计后 1b 波跟进），+24 PROD）→ 0102 主机实测 **588 PROD / 698 q0 / 702 q-1**（三档同增 +24）。11-26 GPS 标签族 1b 波首件 `neon_rot_ldr_at_top_rowmajor_gps_l2_{128k,256k,512k}`（标签重设计为 32 位偏移档族自有格式 `(magic<<48)|(off32<<16)|gen`——母本 16 位 byte_off 上限 65520 在 256k 档窗口即溢出，弃补码校验位换宽度，头注披露分类器需按新解码；标签填充覆盖全窗、互补 magic 语义不变；五缓冲 slice dump，+3 PROD）→ **591 PROD / 701 q0 / 705 q-1**。11-26 续建 **1b 波 k 系六族三档族**（k 系跨距/图案/纯读轴的 L2 版，18 件 24 id）：`{k4gap,k4bgap,k5far,k5inter_rand,k2pureload}_l2_{128k,256k,512k}` + `k7pattern_l2_{128k,256k,512k}`（一文件三测试 k7p_{zero,one,hiham}×3 档=9 id）——k4gap=4 跨距 ldr 前置 8 连 nop（RF 旁路窗臂）/k4bgap=4 跨距 store 背靠背（ALU→store-data 旁路臂）/k5far=5 跨距远邻/k5inter_rand=5 跨距随机交错/k7pattern=zero/one/hiham 三图案轴/k2pureload=纯读风暴臂；统一 batch 模板（块长=档位+2x 窗随机 64B 对齐共享偏移+0x5A 污染）+ 各族 asm 钉死序列逐字保留（objdump 门 21 执行体实证，k4 双族 8 连 nop 块在）；**0102 病核验证协议（2026-11-26 用户裁定）**：k2pureload/k7p_hiham 六件全核**含 179 病核**时两次整机复位（骤死→死寂 3.2-3.6 分钟→平台 watchdog 复位；SEL+EXT4 脏卸载+功率曲线断流三重实证；温度非必要条件——第二次复位前无温度事件），**179 offline 后全核 6/6 pass**——0102 上本族验证一律先 `echo 0 > /sys/devices/system/cpu/cpu179/online` 再跑全核门；健康机器照常全核、测试可能很有效，+24 PROD）→ 0102 主机实测 **615 PROD / 725 q0 / 729 q-1**（三档同增 +24）。11-26 收官 **k3res_l2 三档**（K3 驻留判别格底盘的 L2 版——rowmajor 谱系 19/19 族齐：判别使命披露退役（母本 §5 K3 轴 L1D 驻留裁决为一次性判别），底盘保留为常驻 L2 域慢检测器（GPS 互补 magic 标签+五缓冲读侧计算+rot4+标量金身）；标签沿 gps_l2 32 位偏移格式；512k 档热集 2.5MB 跨 L3 披露；验证门 build 零警告+scalar-golden 门×3+objdump 门×3+179-offline 全核三档 pass+zstd19 回归 pass，+3 PROD）→ 0102 主机实测 **618 PROD / 728 q0 / 732 q-1**（三档同增 +3）。11-27 新建 memcpy 舰队首件**追逐式（随机跳跃、延迟型/指针追逐）双臂** `memcpy_l2_pointer_chase{,_ro}`（`tests/cpu/memory/` 一文件双测试，arch 中立公共列表；故障类原点 = 11-07 soak iter_322 `memcpy_l2_cache_size_neon_fp64` 唯一命中的 null 签名"比对见差、复查无差"——在途 load 返回损坏，同机 10 月 6 次 TLS 读崩溃为姊妹显形）：L2 容量块（探测 L2 与 512KB 取小，N≤65536）每轮 Fisher-Yates 洗成一条随机 Hamiltonian 环，字 = 自描述标签 `0xA5A5|NEXT|PREV|GEN`；行走每跳地址来自上一跳读到的数据（依赖链——编译器/预取器不可瓦解，零 asm，objdump 门实证行走循环 ldr 基址源自上一跳 NEXT 域）；随机乱序 × L2 容量 = 自搅动，每跳长延迟未命中（原议 dc-civac 前沿逐出不可行之修正如实记录——未来目标数据依赖不可预知）；落地即校验（环上前驱唯一性保证环内 NEXT 偏离必被抓；首跳弱校验 + N 跳环闭合检查 + GEN 防陈字），**失败签名寄存器直出**（raw word + 解码 magic/next/prev/gen + from/landed/hop/round——结构性终结 null 签名）；拷贝臂逐跳存 dst（0x5A 污染 + 轮末 memcmp = store 面证人），`_ro` 为 load 路隔离对照臂；验证门：build 零警告 + objdump 依赖链门 + 全核/单线程运行门 + zstd19 回归 + 三注入 scratch RED 自测（PREV 位/NEXT 环内偏离/dst 轮末 memcmp 三失败路径全签名实证）+2 PROD；q0/q-1 口径另含并行线 `db_load_*` 三件 BETA +3（`docs/research/load-addr-failure-test-matrix.md` §10.1，PROD 不计）→ 0102 主机实测 **620 PROD / 733 q0 / 737 q-1**（PROD +2；q0/q-1 +5 = 本双臂 2 + db_load 并行 3）。11-28 追加**混合压力三件 + 银行并发转账守恒判别对两件**（用户双指令：Eaglebu 三段建议系统化——纯 SIMD load/store vector pipe 空转、cache/MMU 与 vector unit 假设解耦、混合指令加压；银行负载提取——多记录同时并行存入读写）：`memcpy_l2_pointer_chase_calc`（memcpy 舰队第二件：追逐环逐跳 NEON 消费链 {w,w^C} 包加累加，序不变写环金身——逐跳校验全过而累加器错 = 向量消费路独有签名）+ `mix_pressure_spectrum`（计算:访存配比谱五档 {纯访存, K=1, K=4, K=16, 纯计算零访存} 轮换，L1 驻留 GPS 双 lane 标签 + 独立期望副本校验（stale/zero/wrong 三分）+ 轮末 scratch memcmp + 序不变逐档累加器金身，激发率随档位分布即压力指纹；**占空比缺陷实测披露**：TEST_LOOP(64) 粒度下 condition 路径内核开销压占空比至 4-7%、已提交件 db_load_addr_capture 同病 3.7%——系统性发现仅上报，本件 1<<14 批粒度修复后全核 user 3m45s）+ `neon_regcalc_chain`（RF 驻留纯 NEON 计算链 8×uint32x4 x=x*M+A，热循环逐指令核验**零 ldr/str**——objdump 门即本件存在意义；数组驻栈被门当场抓住改具名局部量、每轮重锚定金身=单轮终态，两处真实迭代如实入档）+ `db_bank_transfer_cas` / `db_bank_transfer_lse`（银行判别对：256 账户 {balance,gen} 16B 全核并发转账/存/取 = 持续脏行一致性流量，私有缓冲件不可达路径；四本账对账——守恒 mod 2^48/2^64 + 逐账户 gen==tally 点名带方向 + 全局 gen 总账交叉核分判哪本账说谎 + per-thread 账本 join 后对账——四分类归因：丢更新/重复/纯值污染/对原子性破，LSE 臂"两独立 add 分道扬镳"独有签名；cas 臂 ldxr 独占对 10 行 asm + 逐 op 双字 magic 校验，lse 臂 ldaddal 1 行钉死 + HWCAP 诚实 SKIP + 专属 tests_lse_a 库 -march=armv8.1-a（binutils 汇编器门实测，tests_crc_a 同款解法）；双臂 60s×191 线程健康基线零误报 + scratch 注入全归因字段实证）+5 BETA（PROD 不计）；同日对账补记：11-27 深夜 db_load_addr 三件 BETA +3 已入矩阵文档 §10.2（README 链未及单列，并入本条）——基线 620/736/740 → 0102 主机 2026-11-28 实测 **620 PROD / 741 q0 / 745 q-1**（PROD 不变；q0/q-1 = 736/740 + 本批 5）。12-04 新建 `tests/cpu/supplement/` 目录——**假覆盖修复工程 11 批次**（代码级审计实锤 11 项"名义件在场、微架构面实际未实现"，每面 1 件真覆盖版；负载数据全随机 NEON（框架 RNG random64，per-thread 流，`-s` 可复现）+ 双路互检（非对齐主/对齐镜像、NEON 主/标量金身）+ 每批 RED 注入全归因字段实证 + 台账与 gem5 验证实录见 `docs/reports/2026-12-04-supplement-battle-status.md`）：`spinlock_cluster_contention`（同簇锁争用：sysfs cluster_cpus_list 每簇一锁，簇内乒乓 + 逐簇账本对账）/ `spinlock_socket_contention`（跨域配对锁：每锁恰两核分属不同 package，最小跨域乒乓单位）/ `mesh_directed_topology`（NUMA 定向单写者 seqlock 自描述标签流 + 远/本地读者分账，element-exact）/ `atomic_line_boundary_1b`(1B 原子锁 A 行梯度 {0,48,56,60,62,63} + 跨行锁/数据对——ARM64 对齐原子跨行数学不可能性头注披露)/ `atomic_simd_unaligned_v2`（真非对齐指针槽 {1,19,39,63}（mod16={1,3,7,15} 梯度）+ 256b@161 跨行槽，随机载荷非对齐/对齐双路 NEON 逐位互检）/ `atomic_simd_128_neon`（真 NEON 128b 载荷通路 + 标量金身判别对——原 `std::atomic<__int128>` 走 GPR 对零 NEON 覆盖）/ `atomic_simd_512_shared`（全核共享单 64B 通道 4×vst1q 全宽撕裂窗 + 首差 lane 直出）/ `mmu_domain_switch`（madvise(DONTNEED) A/B 条带对打 = PTW 重填 + dTLB churn + 跨页界 8B 抽查——ASID EL0 不可控边界头注披露）/ `numa_affinity_diff`（mbind(MPOL_BIND) 真绑 node0/最远 node 双臂 + 本地/远端差分记账，返回值逐块检查失败诚实 SKIP）/ `l2_residency_controlled`（CAS 单 worker 精确 touch 集 + sysfs 四档梯度 {2×L1D, L2/2, 3/4×L2, 3/2×L2} + str→ldr 转发窗 4 行 asm（objdump 门）——与 L2_cache 族多 worker×多缓冲超集的差异即存在意义）/ `sve_fma_tail_exhaustive`（零 IO 热循环：1024 项边界+随机操作数表批量 svmla_f64_x 全 VL → 轮末 u64 位精确比对标量 std::fma 金身（U5/U6 跨单元互检）；无 SVE 主机诚实 SKIP，SVE 路径 gem5-fi CHAOS SE 三档 VL 256/512/1024 全 `SDCSHIELD_FAILS=0` + checksum 跨档逐字节一致，独立 +sve 库防 NEON 件自动向量化 SIGILL）。+11 BETA（PROD 不计；0102 无 SVE，SVE 件被 spec 过滤在任何 list 口径不可见，`-e` 显式注册后诚实 skip——SVE2 companion 同款先例）→ 0102 主机 2026-12-04 实测 **620 PROD / 751 q0 / 755 q-1**（PROD 不变；q0/q-1 = 741/745 + 10 可见 BETA）。12-04 同日新建 `tests/cpu/instr_cover/` 目录——**633 清单未覆盖 CPU 指令移植工程**（51 件清单 ARM64 适用性裁定：38 件真覆盖 + 13 件三层裁定声明见 `docs/reports/2026-12-04-instr-cover-unreachable-13.md`——EL2 部署边界 9 件（920 有 VHE 但裸机 EL0 不可控，guest 形态可补 HVC/MRS-trap/MMIO-trap 三族）/ RAS 近邻 2 件（使命由 mce_check 承担）/ x86 独有架构 2 件（SMM/x87 无对应，近邻面已覆盖））。38 件全按统一框架形态（init 固定随机数据全线程共享 + init 预计算 golden + run 每轮比对 + 随机 NEON 数据 + 每批 RED 注入验证）：`idiv_family.cpp`（批 A 整除 7 件：SDIV/UDIV W/X 全形态 + 软件恢复余分长除法金身 + msub 代数自洽；x86 语义差异头注披露——窄域 W 形态/除零返回 0/INT_MIN 除 -1 回绕/随机零除数排除 C++ UB）/ `fp_div_sqrt_family.cpp`（批 B FP 除开方 3 件：vdivq/vsqrtq f32/f64 vs 标量 FPU 位精确，x87_sqrt 不移植）/ `branch_family.cpp`（批 C BPU 11 件：64-case switch 跳转表 objdump 门 br_count=352 实证 + b.ne 随机计数 + 减法器目标/别名 stride/前后向/随机/运行期重排 jit 11 形态 + noinline 参数表解释器金身——三处调用点一处未对齐假 BAD 的 JDBG+python 复算定位实录入档）/ `text_family.cpp`（批 D I-cache 4 件：256 模板函数 ~64KB+ 代码 + 函数指针遍历；text2 sysfs 半容自适应；text3 aligned(32)；金身跨上下文一致性权衡披露）/ `excpt_family.cpp`（批 E 异常中断 6 件：信号链完整性/setjmp 计数/yield 乒乓/pid 恒等/madvise 缺页标签/文件读写 tmpfs 探测披露）/ `power_family.cpp`（批 F 电源 7 件：sleep 族跨睡眠链延续真检测面（初版占位分支不诚实已重写）/L3 读流/flip×2 语义改判 NEON-标量频率域切换披露）+38 BETA（PROD 不计）→ 0102 主机 2026-12-04 实测 **620 PROD / 789 q0 / 793 q-1**（PROD 不变；q0/q-1 = 751/755 + 38）。同日新建 `tests/cpu/uarch_frontier/` 目录——**边缘微架构面工程 5 件**（审计框架外最后四个可做面 + ROB 挂账项）：`rob_ctrlbit_dualpath`（ROB 控制位双形态互检——满压形态 8 独立 csel 长链+sdiv 延迟退休 vs 顺序形态 vs 标量模型三方，审计 #10 挂账项闭环）/ `dc_zva_line_integrity`（DC ZVA 行清零+邻行哨兵越界检测，偏移梯度，64B 对齐教训）/ `dc_civac_visibility`（CIVAC 写回跨核可见性——双缓冲槽+seqlock 双检读）/ `sb_saturation_burst`（SB 深度饱和 N 梯度 {8..128} 同址 WAW+异址落地双臂，asm 钉 str）/ `prefetch_stride_consistency`（预取器 stride 变奏四相：64B→128B→反向→随机插入，重训练窗口每读校验）。全 BETA + 3 件 asm（objdump 门 dc zva/civac/str q0 在位）+ per-worker 数据区（全核并发竞争消除——三件全核门实录）→ 0102 主机 2026-12-04 实测 **620 PROD / 794 q0 / 798 q-1**（PROD 不变；q0/q-1 = 789/793 + 5）。12-05 **supplement_real 工程**（158 件假覆盖旧件逐件真覆盖版——用户 A 口径裁定：保留原测试负载、只修正覆盖面；全放 supplement/，命名 <旧件 id>_real；计划 docs/superpowers/plans/2026-12-05-supplement-158-real.md）：单件 10（spinlock_{same_core,cross_socket,crosses_cacheline}_real 簇/跨域/行界同负载绑定版、atomic_simd_{128,256}_unaligned_real 双件真偏移、atomic_simd_128_real NEON 通路、atomic_simd_512_real 共享通道、mmu_split_tlb_arm_real 域翻转轴）+ mesh_real.cpp 33 件（mesh/ 19 + L3_cache_920/ 14——协作块认领+屏障负载保留，宽度轴 sse/avx2/avx512→NEON 1/2/4 组发射，修正=读校验按 NUMA node 分组分账）+ l2_real.cpp 85 件（L2_cache 全族 A 口径——tier 块负载保留 + CAS 单 worker 精确 touch 真驻留修正，28 族计算差异归一五类 mode 披露）+ probe_e_real.cpp 2 件（movbe 基线负载 + mbind 返回值核验——glibc arena 已 fault 页 mbind EINVAL 根因实录与 mmap 修复）+ sve_mesh_real.cpp 18 件 + sve_fma_real.cpp 11 件（SVE 载荷面/零 IO 修正——0102 无 SVE 诚实 SKIP，SVE 路径 gem5 引擎代表续验边界披露）。工程战果入档：RED 抓 U7 全 FF 判定方向真 bug（vmaxvq→vminvq ×3）、批次 3 首读一致态教训两度复发（U7/U8/U9 init 预写 pattern、mesh cleanup SKIP-safe）、宏套宏三次复发（DECLARE_TEST 不可被宏包装——generate-short-ids.pl 扫不到）。+128 BETA 可见（29 SVE 件 spec 过滤口径不可见）→ 0102 主机 2026-12-05 实测 **620 PROD / 922 q0 / 926 q-1**（PROD 不变；q0/q-1 = 794/798 + 128）。12-07 新建 `tests/cpu/0203_pattern/` 目录——**0203 panic 指令序列五形态压力件工程**（五型矩阵 40 件：A/A2 族 AGU 复合寻址流 10 件（lsl3 档位流/双索引/sxtw 符号扩展/四路并行/大立即数 + mrs 基址族 5 形态）、B/B2 族深依赖链+地址合成 10 件（线性 8 级/64 级深链/分叉/环形/ALU 混合 + add/进位/双源/负偏移/缩放地址合成链）、C 族写后读回环 8 件（wr5/8/16_reload + 读写五形态）、D 族读→ALU→写回 5 件（咬合窗三档 + wb 形态族）、E/E2 族读写交织吞吐 7 件（三缓冲环形逐对即时 memcmp/滑窗+0x5A 污染族）；随机数据 + init golden + asm 钉窗 + objdump 门 + RED 注入验证；0203_test 零命中版三死因反向规避（流量/写侧/ALU 消费回归））。12-08 移植 **0203_test V1-V14 族 13 文件 19 实例**（`chase_neon_mlp_k{16,24}`/`chase_neon_far_{llc,dram}`/`chase_neon_dist{1,8,32,128}`/`chase_neon_{numa,tlbwalk}`/`cascade_{text,tls}_chase`/`{addr_shadow,addr_wild}_chase`/`{ldp,tls}_neon_flood`/`trampoline_flood`/`ring_update_chase`/`rw_flood_chase`——见 `README_0203_test.md`）+ **fracture_loop_count = -1 全族 59 处补钮**（arm_add convention 同步——根治 auto-40 微轮骨折：微秒级语义轮被 ~5ms 段切碎 36 万段/30min、每段重建 126 worker 线程 clone 风暴 ~183k/min、CPU 占空 3.8%；`<0 = never` 为框架官方语义（sandstone.h）→ 单段跑满 -t 窗口、链浸润/缓存驻留连续；验收实测 yaml iterations 字段全消 + strace clone 塌缩至 5 次/30s（-n 1 口径）+ zstd19 回归 pass；B3 主线 sdcshield-main 170 处同 convention 先例，0203_pattern 为迁移树漏网之鱼）+ b6879556 五件零参与保护（run 期 per-cpu 参与印记 + cleanup 零参与 report_fail 点名——no-op 静默 pass 是 bug）。全 59 实例 BETA（PROD 不计）→ 0102 口径推算 **620 PROD / 981 q0 / 985 q-1**（q0/q-1 = 922/926 + 59；0102 三口径实测待补——node72 本机（126 核，内核 4.19）实测 q-1 984，host-dependent 以各机实测为准）。12-10 **L3 战役"误杀"平反工程**（用户裁定：2026-11-17~19 L3 能力改造战役误杀 21 件战役前老测试的原逻辑——当时指令仅"迁移有 L2/L3 效果的文件 + 对名义测 L2/L3 实际不达者**加入**检测功能"，实际把初版检测逻辑改写覆盖；总纲计划书 `docs/superpowers/plans/2026-12-10-l3-rework-rename-plan.md`）：21 件初版原样还原（`git show` 提取战役首改前版本 + 前向重建 md5 门 21/21——树文件==blob+id 后缀+形态标签，零逻辑改动），按初版真实功能改名四形态后缀：`_immrd`（写后立即读回校验/转发窗）8 件、`_sumrd`（sum 聚合校验读/写协议，对置换类损坏盲——如实保留为历史检测面）8 件、`_immcmp`（拷贝后整块立即比对）2 件、`_poufetch`（clear_cache 后 PoU(L2) 供数重取执行校验）3 件；另恢复被 418e4e09 误删的依赖头 `tests/cpu/arm_add/arm_add_neon_copy.h`（md5 与 neon_memcpy_cache 存活副本一致）；全 21 件 PROD 级（初版原级）；与现役改造版同 id 前缀不同后缀并存注册（形态覆盖连续性）。验证门全实跑：build 零警告 + 注册门 21/21 新名 --list-tests 命中 + 三形态抽样全核 60s 零误报（user 5095-11436 CPU·s 真满载）+ zstd19 回归 pass。档案：`/home/sdc/xupeng/l3-rework-restore/archive/`（21 件 pristine blob + MANIFEST.tsv md5 账）。4 件被删 FP64 真复制体（1eb9ea31 删除）**用户已裁决维持删除**（2026-12-10）：删除时刻对存活孪生逐字节 100% 重复（同刻 diff 0 行）、对现存树功能 100% 被包含（现存 read_L3 FP64 孪生 element-exact veor 校验检测集严格包含 sum 校验）、出生即战役期复制体（2cbb8b8a）非误杀原版——pristine blob 留档 l3-rework-restore/archive/。→ 0102 主机 2026-12-10 实测 **641 PROD / 1044 q0 / 1048 q-1**（= 620/981/985 + 21 全 PROD 三档同增 + mesh_upi_avx2_write_only_int_ext 1 BETA 不入 PROD 口径）。12-10 续建 **0203 洪流 ext 化打/抓互补工程**（0203 机器跨机方案 + 用户裁决开工：本机故障画像 = 瞬态型（两例命中全靠高频校验当拍抓住、29 轮 seed 重放证伪数据值轴），唯一未系统试过的环境轴 = 带宽饱和形态——ext 件为"打"方钥匙候选，与原件"抓"方同窗互补绝不替换）：`ldp/tls/trampoline/rw_l2_slide`_neon_flood/slide_ext 四件（计划 docs/superpowers/plans/2026-12-10-0203-flood-ext.md，含预注册判读阶梯 ext红+高频红=压力条件型坐实/ext红+高频绿=发作期开单发/全绿=带宽轴证伪进下一轴）——ldp_ext：LDP 对洪流跨行推进 64KB/线程（修掉同源 32B 转发窗边界，~7.3GB/s/线程表内流量）；tls_ext：8192 块×16B __thread 阵 tpidr 寻址密度洪流（objdump 实证 mrs tpidr_el0 在位）；trampoline_ext：蹦床路径深度灌注批深 8→64 页、逐页比对出圈、RED 持久见证缓冲跨 munmap 存活；rw_l2_slide_ext：11-07 命中几何三配方保留 + 当拍 memcmp 出圈纯拷贝流、RED 跨轮重翻存活。全套 ext 化三件套（热循环零 RNG/比对/协议 + 期望 init 冻结只读金身 + VERIFY_SEC 旋钮 20s 默认）；首件四勘误实录（豁免邻居跨界 heal/注入字落错对/verify 半表 50% 逃逸/共享态全核竞争——静态审计门+RED 全核门两道新硬门入计划文档）；mesh ext 同族竞争同日同修。验证门全实跑（build 零警告/注册/冒烟计时/RED -n1×5 + RED 全核新臂/干净全核 60s 零误报/zstd19/密度门 objdump）。+4 BETA（PROD 不计）→ 0102 主机 2026-12-10 实测 **641 PROD / 1048 q0 / 1052 q-1**（q0/q-1 = 1044/1048 + 4）。12-11 **vortex 谱系 A 15 文件 17 实例入库**（0203 序列①②③现场形状直译件——12-01~03 建于 feat/memcpy-alu-neon-20261130、12-11 搬运入 0203_pattern：chase/tls_index/printk_text 三母件 + NEON 面 3 + fp64 双面 3 + _intr rowmajor 钉装载 6 + chase_neon_mlp K2/K4/K8 三档 ML P 倍增轴；逐件双门全实跑：全核 30s 零误报 + RED 三/四臂全红（stale/zero/garbage/wrong-slot/rot-alu/fp64-alu triage 逐字段）+ objdump 门 + 逐字节还原 diff + zstd19；0203_pattern 目录 53→68 文件、59→76 实例）+17 BETA（PROD 不计）→ 0102 主机 2026-12-11 实测 **641 PROD / 1065 q0 / 1069 q-1**（q0/q-1 = 1048/1052 + 17）。12-11 午追加纯 C++ GPR 谱系四件套（gpr_load_mlp_storm 8MB 共享只读风暴 8 槽独立累加器 unroll 8 / cache_miss_gpr_load 64MB 跨页串行依赖追逐 sysconf 动态页 / sync_gpr_burst sense-reversal barrier 全核同步爆发 / tls_branch_stress noinline 调用返回×thread_local tpidr 读—— 两 SDC 命中显形点 glibc memcmp 纯 GPR ldp 在途段的忠实形状直译， 0203 审阅确认"纯 C++×GPR 域"为全矩阵空档；独立库 -fno-tree-vectorize -fno-tree-slp-vectorize 禁自动向量化防轴被静默 换（1/4 件提交版曾混入 6 处 ldr q 已修正）；逐件 objdump 零 NEON 门 + 20s 跑满 + RED 注入必红还原零残留 + 双门（179 离/上线 5/5 pass）， 0203_pattern 目录 68→72 文件、76→80 实例）+4 BETA（PROD 不计）→ 0102 主机 2026-12-11 午后实测 **641 PROD / 1069 q0 / 1073 q-1**（q0/q-1 = 1065/1069 + 4）。12-12 追加 gpr_multi_str{2,3} 同值多路 str 延迟终值判别臂（纯 C++ 谱系 5 写侧补位——用户盲点指令：neon 族命中发生于多次 str 期间，hit1 嫌疑窗 =背靠背双存；读源→0x5A 污染→同值 N 路独立 str→装载风暴→风暴后全路 终值对金身比对；四归因链 SINGLE-STR/LOST-WRITE/PRE-STORE-BAD/DETECTOR-GHOST 为现有件无覆盖的判别面；RED 四臂全红全归因+objdump 背靠背双存铁证+双门 3/3+3/3，0203_pattern 76→77 文件、84→86 实例）+2 BETA（PROD 不计）→ 0102 主机 2026-12-12 实测 **641 PROD / 1071 q0 / 1075 q-1**（q0/q-1 = 1069/1073 + 2）。12-12 晚批 1（0203 出规格/node72 判读需求）：多读末次臂+判决字段+同址 WAW 七新 id——ldp_neon_flood_reread{2,3}（同源 N 次 burst 夹洪流只验末次+CLEAN/DIRTY 判决+死装载入校验）/cascade_tls_chase_reread（TLS 双读末次 门）/rot_consume_wb_waw{,_d1,_d3}（同址异值双存三档距离，WAW 换序/值损坏归因）/rw_flood_chase_waw（两同址对组间异值，CROSS-PAIR 交叉归因）；另 4 原件增强：ldp_neon_flood（死装载+环读回 verdict）、cascade_tls_chase（stage-1 双 verdict）、wr_shared same_slot 档（WR_WAW_SAME_SLOT=1 显式开，wr5/8/16 一改三得）、rw_flood_chase 原件保留对照；全 84 件空白维度"瞬态 vs 持续损坏"+hit1 两义自动化+store buffer 保序（0102 CPU179 写侧谱系对偶）；逐件 RED 臂全红全归因+objdump 门+双门 20s；0203_pattern 77→82 文件、86→93 实例）+7 BETA（PROD 不计）→ 0102 主机 2026-12-12 晚实测 **641 PROD / 1078 q0 / 1082 q-1**（q0/q-1 = 1071/1075 + 7）。12-13 凌晨批 2（0203 瘦身版：2.1 提级/2.2 保留/2.3 砍）：chase_neon_mlp_pc{2,4,8}（per-core 复制版修实测并发度缺陷——本机 A/B 186 vs 111 核有效，1.56×）+ gpr_load_mlp_storm_reread{2,3}（GPR 风暴多读末次臂）；共同增补全 fail 报文行内嵌 seed（random_format_seed 经 sandstone_p.h）补 -s 重放锚点；**有效性门 179 真命中：reread3 九 fail 全落 thread 179 他核零红（双门纪律通过），判决字段全出 CLEAN+TRANSIENT=在途 GPR 装载损坏三重证据（首读净+末次错+内存净，hit1 两义自动化）+2 次 SEGV VA[55:48] 幽灵地址签名于热循环 ldr——同 seed 同 round 不同坏值排除软件确定性，GPR谱系首次命中**（详见 docs/reports/2026-12-13-batch2-dual-gate-and-179-hit.md）；0203_pattern 82→84 文件、93→98 实例）+5 BETA（PROD 不计）→ 0102 主机 2026-12-13 实测 **641 PROD / 1083 q0 / 1087 q-1**（q0/q-1 = 1078/1082 + 5）。12-13 午批 3（0203 出规格 §3 多次 str 多样性 11 id，落位新目录 0203_pattern_str/）：printk_text_vortex_multi_str{5,2}（序列③五连写公告栏判别版——最大单笔欠账，与装侧 reread 构成读写双侧 A/B）+ storm_interleave（异值异址×写洪流间隔）/stp_pair（stp q,q 对存 写侧原形）/defer_long（64 轮驻留）/subword_{b,h,w}（窄存三档）/tls_str_flood（tpidr 写侧）/rw_l2_slide_multi（L2 滑窗延迟验）/wr_interleave_multi（最紧交织×多路）——母体四归因链+seed 报文+≥256KB 洪流硬性条款全继承；可靠性门三连红根治实录（对存越组写/共享 arena 伪影/组步距——arena 伪影伪装 GHOST 硬件签名的指纹教训入库）；双门 12/12+12/12 零红；0203_pattern_str 8→11 文件、10→21 id）+11 BETA（PROD 不计）→ 0102 主机 2026-12-13 午实测 **641 PROD / 1094 q0 / 1098 q-1**（q0/q-1 = 1083/1087 + 11）。**12-15 新建 tests/cpu/0103_pattern/**（0103 CPU27 三连同核 L1D deferred error 画像——11-23 SIGBUS 杀 xhpcg 事件尸检 docs/reports/2026-12-15-0103-cpu27-l1d-hpcg-sigbus-pm.md 驱动）：创始四件（hpcg_gather_fma SpMV gather 链直译 pin 变址 ldr/hpcg_symgs_chain SymGS RAW 链镜像金身算子同构/l1d_rw_resident 32KB L1D 驻留 veor+vadd 不可结合折叠 RMW 风暴/fma64_accum_storm 16 路寄存器驻留 FMA 值面风暴，0e5f5d40）+ 激发压力二批两件（l1d_fill_sig_sweep 768KB fill→evict→refill+候选签名窗 0x70-0x7F 集中轰击+全组合扫掠/hpcg_gather_l2fill 256KB L2-fill 域双装载次序 gather 链，bb8a4fa3）；可靠性门 6/6 全绿（179 离线 191 核×10min×独立 seed，yaml 零红+单段跑满+零切段）；RED 注入 10/10 全臂红；三开发病实录（veor 自逆 CSE 整段删除/动态下标 vacc[] 栈溢出单 lane/精确域 cancellation 54>53 金身算子同构终修）+ TEST_LOOP 批粒度教训（重轮件 N=1<<12）→ 0102 主机 2026-12-15 实测 **641 PROD / 1100 q0 / 1104 q-1**（q0/q-1 = 1094/1098 + 6 全 BETA）。12-16 追加 0103_pattern 激发压力三批 wave-3 四轴四件 7 id（l1d_b2_pair_inval 双 id——locv_b2 113ms 谱系跨核失效→回填轴，判别格基线臂在案；hpcg_gather_mlp_k{2,4,8} 三 id——179 真命中配方 MLP K 阶梯（长延迟×在飞数），K 组 gather 背靠背连发零消费窗；l1d_dirty_evict_storm——CPU27 显形面（脏回写边界）吞吐主轴，768KiB 每行每轮 RMW 出生即脏；l1d_set_thrash_assoc——L1D 内体三轴首件：sysfs 几何自探（双自检不过诚实 SKIP）+ 组饱和 ways+1 乒乓 + 反 LRU 正反序旋转 + 组集中爆发脏排干，提交 67645654/ac5aef3f/77a9d0b1/55256d70）→ 0102 主机 2026-12-16 实测 **641 PROD / 1107 q0 / 1111 q-1**（= 1100/1104 + 7 全 BETA）。

- `-e` / `--test-list-file` **旁路过滤**：显式请求的用例仍会注册，能力不足时诚实 SKIP（附理由）。
- **控制线程**在 `test_init` 前 pin 到芯片最大档（aux 线程与 worker 继承，init golden 与 run lane 档位一致）；每个 SVE/SVE2 worker 重新 pin 并校验读回——pin 被拒 = SKIP，读回不符 = FAIL。
- `SDCSHIELD_ARM64_SPEC_MAX_VL=<bits>` 压低假定的最大档（只降不升，未实现档回退内核授予值）。
- 用例规格声明覆盖由 `scripts/check-arm64-requires.py` 保证诚实。
- **全用例能力矩阵**（868 例逐例：测试域 / 单轮执行时间（轮次）本机实测 / SDC 检测能力 / 复现情况四分类，2026-11-26 生成——脚本机判 + 本机全量计时 + 19 组并行源码深读，覆盖率机械校验 868/868）：[`docs/SDC_TEST_CAPABILITY_MATRIX_CN.md`](docs/SDC_TEST_CAPABILITY_MATRIX_CN.md)。

### neon_920 — NEON 类输入测试运行清单（176 id，2026-11-26）

`tests/cpu/neon_920/`＝NEON 类输入测试的**运行清单包**（源码全在 `tests/cpu/` 原位，本目录不持源码副本）：按包内 `neon-input-inventory.md` 盘点清单（九文件夹判据扫描，剔除在途未完成的 L2_cache 整族后 172 件）整理 176 个测试 id。**2026-11-26 自 feat/migrate-opendcdiag-tests 分支回迁**：分支快照 172 件镜像中 155 件 main 原位已有（不重复移植），缺失的 17 件（fmov L2 对照组 4 + memory-access ma 基件 4 + fmov_train droop/L2L3 对 3 + 写侧快检测器 strfwd/waw2str/dstr4 3 + fp64_dup2/3 2 + barrier v2 1）逐字节回迁原位并接 meson 注册（前置修复 main `dele`(102891dd) 残留的 sdc_fuzzing subdir 死引用一件）。`test_ids.txt` 对照 main `--quality=-1 --list-tests` 注册表 **176/176 在册零缺失**；17 件新测试全部单线程+全核 `exit: pass`，本机（SVE1-256）PROD 计数 728→744。全部 NEON/标量数据面、零 `ARM64_REQUIRES` 门控——无 SVE 鲲鹏 920 主机全量可执行。运行：完整仓构建后 `--test-list-file tests/cpu/neon_920/test_ids.txt` 整包连跑或 `-e <id>` 单跑；性质、回迁明细与差异披露详见 `tests/cpu/neon_920/README.md`。**不接入构建**：无 meson.build、零 meson 引用（同测试 id 重复注册会破坏构建，禁止把本目录加进任何 meson.build）。

### L2_cache — L2 驻留扩展族（19 族 × 128k/256k/512k 三档，57 件 63 id，2026-11-27）

`tests/cpu/L2_cache/`＝L1D 域判别格战役母本（`misc/neon_rot_ldr_at_top_rowmajor*`）的 **L2 驻留扩展族**，2026-11-27 自 feat/migrate-opendcdiag-tests 分支逐字节回迁（main 全缺失，cmp 机验 57/57 一致）。19 族 × 三档：写侧快检测器 L2 版 ×3（strfwd/waw2str/dstr4，恒等直通底盘）、读侧 179 配方计算底盘 ×8（rowmajor 本体/fp64_dump/dump/dualcmp/fp64_dup2/fp64_dup3/str3_checkall/scalar64）、GPS 标签底盘 ×2（gps/k3res；标签重设计为 32 位偏移档族自有格式）、k 系跨距/图案/纯读轴 ×6（k4gap/k4bgap/k5far/k5inter_rand/k7pattern（一文件三测试=k7p_zero/one/hiham）/k2pureload）。几何：块长=档位（128/256/512KB 输入块）、WIN=2×块、每 sweep 随机 64B 对齐共享偏移滑窗 + 0x5A 污染被检区、检查收窄窗口切片；金身=标量全窗复算（issue #373）或族特化（src-窗口 memcmp/NEON 同源复算已知边界如实继承）。**0102 验证协议**（头注 TARGET-MACHINE PROTOCOL）：病核 179 须先 offline——k2pureload/k7p_hiham 全核含 179 时曾两次整机复位（骤死→死寂→平台复位三重实证），179 offline 后 6/6 pass；健康机器照常全核、测试可能很有效。本机（SVE1-256）实测：63 id 整批 `--test-list-file` exit: pass，PROD 计数 744→**807**（+63）。运行：`-e <id>` 单跑或按 id 清单整批；str3_checkall 512k 档 6 缓冲 ×1MB/核全核约 2 分钟，重足迹族请放宽容器超时。

### sdc-fuzzing — 从 panic 信息自动生成测试用例（2026-12-19）

仓库顶层有一个 `sdc-fuzzing/` 文件夹，里面有两样东西：

- **`sdc-fuzzing/sdc-fuzzing`**：从 panic 信息自动生成测试用例的程序。它只用 Python 标准库，在鲲鹏 920 上收集内核 panic 记录，
  分析出嫌疑指令，反汇编后转写为 C++ 负载，自动生成带压力模块的 SDCShield 测试用例，并用两种注错方法自检，全部通过的才保留；
  通过的用例再做检出测试（在全部核上最多运行 5 分钟，统计报错次数），5 分钟内报错 3 次或更多的才写进 adapt 名单。
  运行方法：`python3 sdc-fuzzing/sdc-fuzzing`。需要的权限和辅助工具见 `sdc-fuzzing/sdc_fuzzing/README.md`；
  给支持 SVE 的后续芯片做适配要做的事，见 `sdc-fuzzing/sdc_fuzzing/ADAPT_920B.md`。
- **`sdc-fuzzing/adaptive/`**：自适应的模块化测试用例（adapt 系列）的源码，共 11 个文件（`adaptive_mem_sdc` 一组 6 个、
  `adaptive_l3_sdc` 1 个、`adaptive_ldp_stp` 3 个、`adaptive_ldp_stp_0203` 1 个），对应 6 个测试用例：
  `adaptive_mem_sdc`、`adaptive_l3_sdc`、`adaptive_ldp_stp`、`adaptive_ldp_stp` 的 intrinsics 版本和 L2 版本，
  以及 `adaptive_ldp_stp_0203`。
  2026-12-20 起，adapt 系列加入了 0203 的 CPU31 上检出过 SDC 的六个用例的中间负载和输入输出指令：
  `adaptive_ldp_stp_0203` 是新增的用例（135 个组合，含只用通用寄存器的装载和存储），
  `adaptive_mem_sdc` 追加了 `xor2`、`chase`、`gpr` 三种访存方法（组合由 36 个增加到 54 个）。
  在 0104 上验证（2026-12-20）：`adaptive_ldp_stp_0203` 的 135 个组合和 `adaptive_mem_sdc` 的 54 个组合逐个运行，全部通过；
  八个注入开关（`ADAPTIVE_LDP_STP_0203_INJ=1..5`、`ADAPTIVE_MEM_SDC_0203_INJ=1..3`）打开后都报错，关闭时通过。
  它们由 `tests/cpu/meson.build` 和 `tests/cpu/fmov/meson.build` 引用，和其他测试用例一起编译进 SDCShield。

用例计数（0102 实测，2026-12-20，main 分支提交 `12cf39fb` 的干净构建）：默认名单 655，含 BETA 1023，含 SKIP 级 1027。
2026-12-19 测得的数字是默认名单 641，含 BETA 1107，含 SKIP 级 1111；它测于 feat 分支的测试并入 main 之前，
当时仓库里还有 100 个 sdc-fuzzing 生成的用例（`tests/cpu/arm64/sdc_fuzzing/`），这些用例现在不在 main 里，
所以那组数字在 main 的干净构建上复现不出来。
sdc-fuzzing 曾根据本机的 panic 记录生成 5 个 BETA 用例，并全部通过七项验证；随后按“15 分钟内检出 SDC 才提交”
的规则做了检出测试（5 个用例各在全部 192 个核上运行 15 分钟，CPU179 在线），全部没有检出 SDC，
因此这 5 个用例没有入库，已从工作区删除。生成用例的程序保留在 `sdc-fuzzing/` 文件夹里。
2026-12-22 起，生成的用例带上了在有效用例里起作用的触发条件（作为数据读取的缓冲区填随机的 64 位数、循环开头的读取、
运算轮换、连续写两次），每个嫌疑指令序列还多生成一个 16 字节读取的版本；并且只有通过检出测试
（5 分钟内报错 3 次或更多）的用例才会写进 adapt 名单，说明见 `sdc-fuzzing/sdc_fuzzing/README.md`。

### FARRON — 运行时 SDC 守护系统（2026-12-20）

仓库顶层有一个 `farron/` 文件夹，里面是在应用运行期间不停检测 CPU 静默数据损坏的守护程序 farron：
应用运行在可靠核上，检测用例按优先级定期巡逻，温度越界时自动降低测试负载，发现新错误时触发深度诊断，
最后由健康分析决定是只屏蔽缺陷核，还是让整颗处理器退役。它调用本仓库构建出来的 sdcshield 运行用例。
运行方法：先执行 `cp farron/farron.conf.example farron/farron.conf` 并按机器修改，再执行 `python3 farron/farron.py run`。
需要的条件、全部命令和配置项见 `farron/README.md`；设计依据与实测数据见 `farron/DESIGN.md`。

### neon_920 — NEON 类输入测试收集包（172 件，2026-11-26）

`tests/cpu/neon_920/`＝NEON 类输入测试的**复制快照收集包**：按 `docs/research/neon-input-inventory.md` 清单（用户指示剔除在途未完成的 L2_cache 整族，223→172，清单节已移除）自单一提交 `8581fa3f` 复制 172 件源文件——子目录镜像 `tests/cpu/` 七个原文件夹（fmov/fp64/L3_cache_920/memory-access/misc/neon_memcpy_cache/vector），`git show` 导出 cmp 机验 172/172 字节一致、原位零改动。**不接入构建**：无 meson.build、零 meson 引用（同测试 id 重复注册会破坏构建；ninja `no work to do` 实证构建图零影响）。`test_ids.txt`＝176 个测试 id（k7pattern 一文件四测试、spinlock even/odd 一文件双测试、7 个 fmov_train 同 id 双声明去重后各计 1），对照 `--quality=-1 --list-tests` 注册表 176/176 在册零缺失，且全部 NEON/标量数据面、零 `ARM64_REQUIRES` 门控——无 SVE 鲲鹏 920 主机全量可执行。运行：完整仓构建后 `--test-list-file tests/cpu/neon_920/test_ids.txt` 整包连跑或 `-e <id>` 单跑；性质与指引详见 `tests/cpu/neon_920/README.md`。

### SVE 用例全 VL 验证矩阵（2026-10-30 收口）

190 个 SVE 用例（tag∪name 枚举口径）× 128/256/512-bit 三档真实证据矩阵（570 格）：**560 pass（469 直绿 + 91 有界几何）+ 1 合法 SKIP + 9 gem5 边界格 + 0 FAIL**，本轮运动零测试代码缺陷。三档采集：128 = `SDCSHIELD_ARM64_SPEC_MAX_VL=128` 进程内降档、256 = 原生（各 2 seeds）、512 = gem5 SE 跑真二进制；证据钉在冻结基线 `12ccda540fd4`。范围限定（整机重启候选信号、clamp 下限证据强度限定、seed1/seed2 证据不对称披露）与逐腿分诊全链原载全 VL 战役证据 `docs/evidence/sve-all-vl-campaign.md`（已随 `fbb84c2b` 清理出库，git 历史 `fbb84c2b^` 可取回；原始 matrix/triage 文件早已随 31f6a99e 清理出库，git 历史 `31f6a99e^` 可取回）。

| 检测域 | 代表用例 | 检测能力 |
|---|---|---|
| 内存 / 拷贝 | `memcpy_l{1d,2,3}_cache_size`、`memcpy_l2_cache_size_neon_fp64`、`memcpy_rewr`、`mem_disambiguation`、`mmu_stress_arm`、`random_access_sweep` | 各级缓存带宽、store-to-load 转发、跨行一致性与内存序、TLB 扰动、大 mmap 随机偏移/块长扫掠（NEON RMW 字节精确校验，knob: mode/valmode/size_mb）；FP64 NEON 数据通路 L2 拷贝+FMA 字节精确变体（标量 libm fma golden + IEEE-754 特殊值类别检查） |
| 缓存 / 互联 | `cachebounce`、`mesh_upi_*`（46，含 18 个 SVE 变体） | cache line 弹跳、CLFLUSH 压力、MESH/UPI 多核读写协同 |
| 锁 / 原子 | `lock*`、`lockless_cmpxchg*`、`atomic_simd_*`、`spinlock_*`（47；源码 glob 计 49，`atomic_simd_{128,256}_unaligned` 2 项 meson 注释不构建——构建口径 47） | 锁指令、无锁 cmpxchg、128/256/512 位原子、自旋锁各类竞争（ARM64 atomic） |
| 向量 / SIMD | `swizzle`、`insert_extract`、`kreg1`–`kreg9`、`gather*` | NEON 排列/插入抽取、掩码寄存器（x86 k-reg 仿真）、gather/scatter |
| FMA / 浮点 | `fma`、`fma_patterns_*`、`fma_tail*`、`fpu_special_values` | FMA 模式与尾数精度穷举、特殊值逐字节 golden 比对 |
| 算术 / 大整数 | `adcx`、`adox`、`adcxlong`、`adcx_arm`、`bigint_mulx_arm`、`gmp_big*` | 进位/溢出链、GMP 大整数乘加、高汉明距离操作数压满加法器 |
| CRC / 校验 | `crc32`、`isal_crc{32,64}_*`、`zpclmul*` | `crc32` 指令、isa-l CRC32/CRC64 各标准、zlib PCLMUL 折叠 |
| 压缩 | `zlib*`、`zstd*`、`zfuzz`、`zlib_isal`、`zlib_check` | zlib/zstd 压缩-解压往返、各级别、fuzz、isa-l deflate/inflate 往返（`-O zlib_isal.level=0..3` 扫四套 match-finder 数据结构）；`zlib_check` = level-1 deflate 压缩流逐字节 golden（合成标识符文本载荷、默认 10 s 满窗、失败输出 xor/方向/offset-mod-8 指纹，源自 CPU 142 现场复现脚本） |
| 线性代数（Eigen） | `eigen_gemm_*`、`eigen_sparse`、`eigen_svd*`（含 `_cdouble_sve`；14 个 SVE 用例各有 `_sve2` 配套——armv8.2-a+sve2 编译目标（GCC 10+ 可编；march 切换与 objdump A/B 审计链原载 SVE2 配套审计 `docs/evidence/sve2-companion-objdump-audit.md`，已随 `fbb84c2b` 清理出库，git 历史 `fbb84c2b^` 可取回），门控 SVE2） | GEMM、稀疏 Cholesky、SVD（BDCSVD/Jacobi）施压 FMA/向量 |
| 线性代数（OpenBLAS） | `openblas_dgemm`、`openblas_sgemm`、`openblas_zgemm`、`openblas_cgemm`、`openblas_lu` | NEON FMA 微内核 GEMM 四种 lane 组织，每迭代 copy/compute/verify；`openblas_lu` = LAPACK dgesv 主元分支 + 三重 golden 比对；knob 语义见「Test knob」总表 |
| 超越函数（SLEEF） | `sleef_neon`、`sleef_sve` | 多项式 FMA 依赖链 × 宽向量，逐字节 golden 比对；u10 + u35 双精度档 + asin/atan/cbrt/log10/sinh/tanh/pow 函数族；`sleef_sve` 需 SVE 硬件（无则干净 skip），all-VL 128..1024-bit 真 VLA；足迹旋钮见「Test knob」总表 |
| FFT（pocketfft） | `pocketfft_fft` | 复数 FFT + 实数 rfft 前向 golden 比对：位反转抽取重排 + 旋转因子 FMA 蝶形链；`-O pocketfft_fft.n=N` 扫因子谱系（pow2 / Bluestein 质数 / 混合 radix） |
| IPSec / 密码 | `ipsec_*`（70，含 24 个 SVE 移植变体） | AES-CBC/CTR/GCM、HMAC-SHA1/2、XCBC/CMAC/3DES-DOCSIS 于 NEON / SVE |
| OpenSSL SHA | `openssl_sha`、`openssl_sha3`、`openssl_sm3sm4` | SHA-2 加法链、SHA-3/SHAKE Keccak 置换、SM3 摘要 + SM4-CBC 加解密往返（国密整数通路）vs golden |
| ARM 加密扩展 | `arm_crypto` | AES（AESE/AESMC）crypto 数据通路 |
| 虚拟化 / 系统寄存器 | `vmx_vmexit_*`、`vmxmsr` | guest 触发 vmexit 退出路径一致性 |
| ARM64 SDC 专项 | `arm64_sdc`、`power_virus_dit`、`ooo_dep_chain_arm`、`lsu_store_forward_arm`、`l2c_cross_cache_line_arm`、`mmu_split_tlb_arm`、`sve512_gather_scatter_arm`、`sve512_f64_chain_arm`、`sve512_f64_special_arm`、`sve512_f32_chain_arm`、`sve512_stencil_axis_arm`、`sve512_xlswave_ctx_arm`、`sve512_f64_chain_svd`、`sve512_f64_special_svd`、`sve512_f32_chain_svd`、`sve512_gather_scatter_svd`、`libomp_ctx_arm`、`sme_za_tileview_arm` | di/dt 电压骤降、乱序依赖链、LSU 转发、L2 跨行、MMU/TLB/页表遍历器、SVE 全向量长 f64/f32 FMLA 串行链与特殊值链（NaN/Inf 类别比对）、SVE gather/scatter 间接索引数据通路、stencil 轴核与 XLSDFT 复合上下文触发配方复现器（三阶段字节精确 memcmp + VA[63:48] 地址金丝雀）、SVD 尺度工作集变体、libomp fork/join 上下文仿真（三层校验）、SME ZA tile 语义压力（需 clang +sme 工具链）。SVE/SME 类按真实能力门控：无 SVE 诚实 SKIP，all-VL 128..1024-bit 自适应；无 HWCAP2_SME 或超范围 SVL 诚实 SKIP |
| SDC 激发增强套件（2026-09-17 研究落地，2026-10-12 合并） | `sve512_nt_reload_arm`、`sve512_fmmla_arm`、`sve2_cross_precision_arm`、`sve512_fcmla_arm`、`sve512_pred_ops_arm`、`sve_fpcr_cartesian_arm`、`fpcr_rounding_cartesian_arm`、`power_virus_dit_sve_arm`、`mesh_upi_avx512_symm_f64`、`sme_fmopa_za_arm` + 既有测试增强 | 针对已知鲲鹏故障签名与 SEVI(ASPLOS'26)/ITHICA 研究结论定向编写：**nt_reload** = NUMA3 VA 通路非时间访存（ld1rd/ldnt1d/stnt1d）；**FMMLA/跨精度/FCMLA/谓词** = 此前零指令级覆盖的 SVE2 数据通路（矩阵外积、FP16/BF16 加宽乘加、复数 FMA 全旋转、谓词网络）；**FPCR 笛卡尔** = 舍入模式 × FZ 8 配档全扫；**power_virus SVE** = 全宽 di/dt 病毒；**mesh f64** = 首个 FP mesh 变体；**SME FMOPA** = 纯 inline asm 的 ZA 外积链。既有增强：sve512 链族值域旋钮 `-O <test>.bounded=0\|1`（SEVI Obs.19 有界/无界域 SDC 频率差 245×）。SVE/SME 类在 920 上干净 skip，byte-exact golden 真机首验在 cn23154（SVE512 故障机） |
| ARM64 触发配方 | `agu_stress_2src`、`neon_rot_2src`、`neon_rot_ldr_at_top_rowmajor`、`movbe` 系列（`movbe`、`movbe_dump`、11 个 `movbe_dump_probe_*`） | AGU 吞吐施压（2 源加载 + 旋转 ALU + store/reload/store）、core-179 配方的 NEON 向量通路判别、ldr_at_top 扫描顺序变体（升/降序交替）、core-179 字节交换往返触发探针组 |
| opendcdiag 研究仓迁移组（2026-11-02，111 用例） | `spinlock_stale_read{,_xchg}`、`locv_a{1,2,3}_mrn_*`、`locv_b{0,1,2}_mrn_pair_*`、`eigen_gemm_double_ab_split`、`aor_{math,string}`、`cbw_arm`、`sdc_fuzz_000`–`sdc_fuzz_099` | core179 读路径缺陷类差分探针（CAS vs xchg 臂定位故障层）；LOCv 战役 A/B 六臂（bypass-gap / split-consumer / pair 假共享）；Eigen GEMM 内外校验判别；Arm Optimized Routines sincospi/memcpy vs golden（vendored `third-party/arm-opt` 静态链入）；L1 fuzzing 生成的 core179 复现器方阵（Eigen 稀疏 Cholesky，BETA 级 + 配套生成器 `scripts/generate_sdc_fuzz_cases.py`）。原组内 `arm0102_*` 基础 10 项（fma/ins_ext/kreg×6/swizzle）已于 2026-11-03 退役（`ff74f226` 删源、`418e4e09` 清 meson 引用；`_sve` 变体仍在 `sve/kreg/` 注册） |
| arm_add 写可见性探针组（2026-11-02，7 用例） | `store_visibility_cross_class`、`store_lost_write_detect`、`barrier_after_lock_store`、`low_load_cache_pressure`、`str_instruction_stress`、`cache_stress_clflush`、`cache_stress_memcpy` | str 失效故障报告五维探针：跨一致性域写可见性（屏障前后双读）、哨兵三层回读丢写阶梯（同核→跨核→dsb 后）、锁+屏障路径丢写（真 ldaxr/stxr 接力）、低占空比跨核扫（5-30% knob `duty_us`，补 633 无低负载覆盖的空缺）、四宽度 str 密写+完成态快照校验（seqlock 式防撕裂）；633 #210/#211 ARM64 等价对照对（DC CIVAC 冲刷干扰复制 vs 纯复制）。全部注入反验实证（模拟丢写 7/7 FAIL 检出） |
| SVE 版 avx53 套件（`tests/cpu/sve/` 中 52 个 avx 命名移植；该目录共 171 个 SVE 用例） | `fma_tail_sve{,_wide}`、`fmatail_sve{,_wide}`×4 对、`fma_patterns_sve_wide_{ps,pd}`、`mesh_upi_sve_*` 18 个、`ipsec_*_sve{,_wide}` 24 个 | 52 个 avx 命名 NEON 测试的 SVE1 移植（负载环境与 golden 模式全保留；命名 `_avx/_avx2→_sve`、`_avx512→_sve_wide`）。FMA 10 + Mesh 18 = 纯指令替换（SVE 谓词访存）；ipsec 17 = EVP 加密 + 多流 SVE HMAC（SHA 内核与 OpenSSL 全向量比对）+ 7 个 EVP-only（GCM/CMAC/XCBC）如实标注。构建于 `tests_sve_avx53*` 库（`-march=armv8.2-a+sve`，init 探 HWCAP_SVE 干净 skip）。原先同目录的 eigen 1 = 自写 Householder 双对角化 SVE 负载（`eigen_svd_bidiag_sve`）已退役（2026-11-02，issue #410 后存在理由消失，dense SVE FMA 场景由 eigen_svd_double_sve 承接）——本目录 eigen 子目录已空 |
| IST 硬件自检 | `ist`、`ist_array`、`ist_sbaf` | ARM64 In-Silicon Test（当前 placeholder，见下表） |

### 用例质量分级

| 级别 | 名称 | 运行条件 | 实有数量（0xd02 SVE1 主机实测，选择期过滤后） |
|---|---|---|---|
| -1 | SKIP | `quality >= -1` | 8 |
| 0 | BETA | `quality >= 0` | 110 |
| 2 | PROD（默认）| `quality >= 2` | 571 |
| | **合计** | | **689** |

> 上表为 ARM64 gcc 构建的源码全量口径（2026-11-03 merge 复核，口径为构建出的 sdcshield 二进制 `tests` section 实例机械计数）。运行时实际数量随芯片 spec 过滤，各主机带日期实测、merge 审计与推算口径说明以实测为准——完整链与 SVE2 配套的 WHILEWR 诚实边界、gem5 功能验证链原载 `docs/evidence/` 台账与审计两文档（已随 `fbb84c2b` 清理出库，git 历史 `fbb84c2b^` 可取回）。

- **BETA（`--quality=0`）**：`arm64_sdc`、`arm64_sdc_sve`、`arm_crypto`、`ist_sbaf`、`neon_add`、`neon_add_sve`、`sched_storm×4`、`sdc_fuzz_000`–`sdc_fuzz_099`（100 个 core179 复现器，2026-11-02 迁移）
- **SKIP（`--quality=-1`）**：`eigen_svd_jacobi`、`eigen_svd_jacobi_cdouble`、`eigen_svd_jacobi_double`、`eigen_svd_jacobi_fvectors`、`eigen_svd_jacobi_sve`、`eigen_svd_jacobi_cdouble_sve`、`eigen_svd_jacobi_double_sve`、`eigen_svd_jacobi_fvectors_sve`、`eigen_svd_jacobi_sve2`、`eigen_svd_jacobi_cdouble_sve2`、`eigen_svd_jacobi_double_sve2`、`eigen_svd_jacobi_fvectors_sve2`

### 占位用例的诚实跳过

暂未实现的特性用例返回 `EXIT_SKIP` 并附理由（而非 `EXIT_SUCCESS` 伪装通过）。实测 `skip-reason`：

| 用例 | 跳过理由 |
|---|---|
| `ist` / `ist_array` / `ist_sbaf` | `to be implemented (placeholder): ARM64 In-Silicon Test (IST) backend not yet available; test reserved as the counterpart of Intel IFS` |

> `mce_check` 是真实 EDAC 后端测试（统计 `/proc/interrupts` 的 EDAC `ce/ue_count`），实测 `exit: pass`，非 placeholder。

### `smi_count`（ARM64）：CNTVCT 时序毛刺探针

`smi_count` 是真实探针（2026-10-31，issue #7）：每个 CPU 一 worker 在测试窗口内连续读架构计数器 `CNTVCT_EL0`（用户态 `mrs`，~25ns/读），统计相邻读间隔 >100µs 的"被偷走时间"事件（次数、>1ms 严重数、最大值、累计值），非零才经 `log_platform_message` 报告（INFO 级，`-vv` 可见），永不失败。**语义边界**：探针无法区分毛刺来源（固件 SMC/EL3、虚拟化偷取、中断风暴、内核调度抢占），与 x86 的 MSR 0x34（仅计 SMM、覆盖整个运行期）语义不同；ARM64 版观察窗口是本测试自身运行窗口（fork 模型下 preinit 起的后台监控线程无法存活到子进程）。裸机 ARM64 不存在内核可见的固件抢占计数器——本探针是可用的最接近等价物，定位是**解释其它测试时序抖动的逐 CPU 噪声地图**，不是固件事件计数器。若内核禁用 EL0 计数器访问（`CNTKCTL_EL1.EL0VCTEN=0`），init 的 SIGILL 守卫会诚实 SKIP；**`--inject-idle` 下本用例计数无效**（框架注入的 sleep 会被计为毛刺）。x86-64 版仍走 MSR 0x34（零改动）。

**能力门控的诚实跳过**：17 个多流 HMAC 的 ipsec SVE 用例（`*_hmac_sha*` / `*_sha2_*`）每条 HMAC 流占一个 SVE lane，**流数 = 运行时 lane 数**（sha1/224/256 为 `svcntw()` 4..32 流、384/512 为 `svcntd()` 2..16 流，128..1024-bit 全档自适应），经框架层 `arm64_require_sve_vl` 门控；`data_size` knob 上限钳制到 HMAC 组装缓冲容量。无 SVE 的硬件在框架级守卫处跳过；流数参数化形态经 gem5-fi `sve_sha_dual` 四档 16-run 实证（FIPS 标量参考逐流字节级比对）。

### `memcpy_rewr`：MPSC memcpy 一致性压测

GlusterFS IOT 调度器衍生的多生产者/单消费者队列 memcpy 一致性压测（ARM64 专属）：producer 经 4 优先级链表队列投递，consumer 对线程私有 `mem_info_s` 的 b1..b5 做五路 memcpy 并逐字节比对——拷贝不崩溃但不一致即为 SDC。无 conf 文件时自动退化成原版独立工具的默认模式（不 skip）。

**conf 模式**（`tests/cpu/memory/memcpy_rewr_strategies.conf`，仓库默认提供）——`SANDSTONE_STRATEGY_INDEX` 轮转选策略，`SANDSTONE_STRATEGY_CONF` 覆盖路径：

```bash
for i in 0 1 2; do SANDSTONE_STRATEGY_INDEX=$i ./builddir/sdcshield -e memcpy_rewr -t 5000; done
```

| INDEX | 策略 | 拓扑意图 | 推荐场景 |
|---|---|---|---|
| 0 | `numa_cross_node`（`numa_split`） | 跨 NUMA 节点 barrage，数据移动穿跨 die 一致性 Fabric | 多路/多 NUMA 机器的互联压力 |
| 1 | `same_die_l3_brawl`（`die_even_odd`） | 同 die/cluster 内 even/odd 核对打，流量锁死单 L3 slice + ring bus | 单 die 内 L3/环网压力 |
| 2 | `few_producer_many_consumer_storm`（`first_n_producers`，`producer_count=4`） | 少写多读，诱发目录控制器 Invalidate 广播风暴 | snoop/目录控制器压力 |

**默认模式**（conf 缺席或部署机无源码树）——全核并行自适应：`block_size = clamp(MemAvailable×50% ÷ 线程数 ÷ 6, 64 KiB, 2 MiB)`、`producer_count = max(1, 核数/12)`（对齐原版参考参数 p 0..3 / c 0..47）；conf 存在但损坏/不可读仍然 loud skip。参考实测（Kunpeng 920 128 核，MemAvailable ≈ 22.5 GB）：默认模式 block_size 封顶 2 MiB、峰值 RSS ≈ 1.52 GiB 无 OOM；conf 三策略全核（`-t 3000`）三档均 `result: pass`。

### `memcpy2_neon`：LSU/MMU 微架构压测（页尾跨页 + STLF + TLB 杀手）

ARM64 专属（`tests/cpu/neon_memcpy_cache/`），怀疑面 LSU + MMU：大窗口非对齐 NEON 拷贝（4K..4 MiB 段、跨页锚定首向量）、紧窗口 STLF（窄写宽读 partial-forwarding 无分支模板 + 24 条 burst `str q` store-queue 背压）、周期 mprotect 热页翻转 + 同址重拷、MADV_DONTNEED PTE 拆除，以及独立的 `mmu` 子模式——LCG 全周期页置换序连续访问 4096 页、每页只做页尾跨页 32B RMW（chase/随机序每 sweep 轮换，THP 双保险），把 walk 密度从顺序拷贝的 ~十万/s 量级提到 M/s 量级，专攻 64K 页 L2 TLB/PTW。校验为字节级 oracle（1 MiB 基表 + epoch/cpu/块号密钥，消 1 MiB 混叠），观测通路 GPR `ldp` 与写侧 NEON `stp` 不对称化；失败日志含 16B 现场 + 128B 上下文 + pagemap PFN。

单变量诊断与执行器环境变量（详见源码头注；战役级执行 `scripts/run/memcpy2_neon_repro.sh`，PMU 采样 `scripts/memcpy2_perf.sh`——事件按现场 `perf list` 探测，不存在打印 unavailable 不伪造）：

| 变量 | 取值 | 作用 |
|---|---|---|
| `SDCSHIELD_MEMCPY2_MODE` | `all`（默认）/`copy`/`stlf`/`regen`/`protect`/`mmu` | 单变量子模式选择（mmu 独占迭代，不跑 copy/STLF） |
| `SDCSHIELD_MEMCPY2_PAGE_SIZE` | `4096`/`32768`/`65536` | 覆盖几何页大小：在 4K 主机模拟 64K 跨页几何（pagemap 仍按真实页查） |
| `SDCSHIELD_MEMCPY2_INJECT` | `source`/`destination`/`guard` | 检测器自检（默认关）：cpu 0 首次主拷贝注入一个脏字节，日志标 `SELFTEST-INJECTED` |
| `SDCSHIELD_MEMCPY2_REGEN_EVERY` | 整数 ≥1（默认 64） | 每 N 迭代一次全区 MADV_DONTNEED（4.19 全局 mmap_sem 调频旋钮） |
| `SDCSHIELD_MEMCPY2_PROT_EVERY` | 整数 ≥1（默认 64） | 每 N 迭代一次 mprotect 热页翻转 + 同址重拷 |
| `SDCSHIELD_MEMCPY2_STATS` | 文件路径 | 每 worker 追加一行覆盖率（迭代/字节/跨页/锚定/regen/protect/mmu_sweeps/mmu_pages） |

## 压测的整体运行方法

离线检测用 `scripts/run/sdc_detect.sh` 运行，型号、类别和停止规则都写在脚本里。默认一轮接一轮循环运行，
直到全部用例累计报错达到阈值；`--once` 只跑一遍：

```console
bash scripts/run/sdc_detect.sh 920 --dry-run        # 先看报告和将要运行的用例，不运行
bash scripts/run/sdc_detect.sh 920                  # 920 默认：NEON + eigen，循环运行直到累计报错 5 次
bash scripts/run/sdc_detect.sh 920b                 # 920b 默认：SVE + zlib
bash scripts/run/sdc_detect.sh 920b --once          # 名单只跑一遍
bash scripts/run/sdc_detect.sh 920f --smoke --once  # 快速自检单遍（每类最多 2 个用例，每个 3 秒）
bash scripts/run/sdc_detect.sh 950 full             # 950 支持的全部用例 + adaptive 组合 + sdc-fuzzing
```

### 运行顺序

1. **默认模式**（不带 `full`）：按型号默认类别运行（920=neon,eigen；920b=sve,zlib；920f=sve2,sve,sme；950=sve2,sve,zlib），
   只收 `quality != SKIP` 的非 adaptive 用例，不展开 adaptive 组合。
2. **full 模式**：先按清单顺序运行该型号支持的全部非 adaptive 编译用例（所有 quality 级别，含 SKIP），
   再展开 adaptive 行（6 个用例共 318 个组合，组合数来自源码 `*_COMBO_COUNT`，已写入清单）。
3. **sdc-fuzzing**（仅 full）：第 1 轮名单跑完、且没有因累计报错停止时，若源码树存在 `sdc-fuzzing/sdc-fuzzing`，
   运行 `python3 sdc-fuzzing/sdc-fuzzing --no-detect`；生成的用例里本机可运行的立即按同样的时间窗规则运行一遍，
   并以 `sdc-fuzzing` 级别追加进名单参加后续轮次。生成失败只在结果行记一句备注，不计入报错；
   随包环境没有 sdc-fuzzing 时自动跳过并在结果中说明。
4. **循环**：一轮跑完没有达到停止条件就开下一轮，每轮一个子目录 `round-NNNN/`；用了 `--once` 或达到
   `SDC_DETECT_MAX_ROUNDS`（默认不限）时不再开下一轮。

本机不能运行的用例（不在 `sdcshield --list-tests` 输出里的）不会运行。自动识别型号按
`/proc/cpuinfo` Features 的 `sme`/`sve2`/`sve` 判定；显式型号优先。型号能力高于本机时会打印提示，但不静默替换。

### 用例来源与报告

- **源码全量**：`scripts/run/sdc_detect_manifest.tsv`，由 `scripts/run/gen_sdc_detect_manifest.py` 扫描
  `tests/` 与 `sdc-fuzzing/adaptive/` 的 `DECLARE_TEST` 生成（family/requires/min_vl_bits/quality/arch/combos）。
  `scripts/build.sh` 构建成功后自动刷新；三条打包链路在打包时现场生成；CI lint 用 `--check` 校验入库清单。
- **二进制全量**：`sdcshield --list-tests-isa`，输出每个已编译测试的
  `id<TAB>requires<TAB>min_vl_bits<TAB>quality`（含本机不可运行用例）。
- 执行集 = 源码清单 ∩ 二进制全量 ∩ `--list-tests` 可运行集，再按型号能力与类别筛选。
- `report.txt` 给出（英文标签）：型号与识别依据（Model）、模式（Mode）、清单/二进制计数（Manifest/Binary）、
  差集（Source-only/Binary-only）、requires 不一致数（Requires-mismatch）、
  型号支持/本机可运行/本次执行数（Model-supported / runnable / selected）；完整差集在 `report-ids.txt`。

### 停止规则

所有模式的停止规则相同。每个用例最多运行 300 秒。用例一报错，这次运行就结束，记 1 次报错，然后立刻重新运行它，
直到它不再报错或 300 秒用完，再按名单前进。
每次报错都计入同一个全局累计，跨用例、跨轮次相加（`skipped` 和 `incomplete` 不计）。累计到 5 次
（`SDC_DETECT_FAILS`）时整个流程立刻停止，现场全部保留；否则一轮接一轮循环，默认不限轮数，
用了 `--once` 或达到 `SDC_DETECT_MAX_ROUNDS` 时正常收尾。
某一轮跑完没有任何用例得出结论（全是 `skipped` 或 `incomplete`）时按准备失败退出（退出码 1），不再开下一轮。

> **旧的“单用例达标”判据已经废弃。** 以前是“单个用例 300 秒内报错 10 次算达标，找到 5 个达标用例才停”。
> `SDC_DETECT_FAILS` 现在是全局阈值，`SDC_DETECT_QUALIFY` 被忽略，没有参数能恢复旧判据；只要跑一遍请用 `--once`。

全部用例都不报错时，每一轮都要把每个用例跑满 300 秒；一轮的时长按报告里的 “selected”（本次执行）数估算，
总时长由轮数决定（默认不限）。

### 结果

结果目录默认是当前目录下的 `sdc-detect-<日期时间>`。每轮一个子目录 `round-NNNN/`，这一轮每次运行的结果文件
（yaml）和控制台输出（`*.yaml.console`）都在里面；`summary.txt`、`report.txt`、`report-ids.txt` 和 `list.txt`
在顶层。`summary.txt` 跨轮累计追加，每个用例每轮一行（列名 `round|level|test|combo|fails|seconds|verdict|total`）：
轮次、级别（family 名，adaptive 组合为 `adaptive`，sdc-fuzzing 生成的用例为 `sdc-fuzzing`，自定义名单为
`custom`）、用例名、组合号、本窗口报错次数、用时秒数、结论、写入这一行时的全局累计。
结论是 `failed`（本窗口有报错，已计入全局累计）、`no-error`（无报错）、`skipped`（跳过）、
`incomplete`（未完成）之一。最后一行 `result|…` 是整个流程的总结，有三种：

- `SDC detected: <N> failures in <R> rounds (last: <用例> round <轮次>)`：全局累计达到阈值，流程停止。
- `no SDC in <R> rounds (fails_total=<K>)`：`--once` 或轮数上限走完，累计报错 `<K>` 次，没有达到阈值。
  `full` 模式下这一行后面可能带一句 `; sdc-fuzzing …` 的备注。
- `interrupted (fails_total=<K>, rounds=<R>)`：被 Ctrl-C 中断，已有结果保留。

`no SDC` 只表示全局累计没有达到阈值：`fails_total` 可能大于 0，退出码 0 不代表没有报错，要看控制台的 `FAIL #` 行和 `total` 列。

每轮开始时控制台打印 `== round <N> start <时间戳> (fails_total=<K>)`；脚本本身不计算 time-to-fail，
事后计算时以这个时间戳为参考点。长期驻留时结果目录随轮数持续增长（每次运行各留一份 yaml 和控制台输出，
用例报错后重跑会多出份数），需要自己留意磁盘占用。

### 可以调整的参数

| 环境变量 | 默认值 | 含义 |
|---|---|---|
| `SDC_DETECT_WINDOW` | `300` | 每个用例最长运行的秒数 |
| `SDC_DETECT_FAILS` | `5` | 全局累计报错多少次就停止整个流程 |
| `SDC_DETECT_MAX_ROUNDS` | `0` | 轮数上限，0 表示无限循环；`--once` 等同于 1，并优先于此变量 |
| `SDC_DETECT_QUALIFY` | — | 已废弃、被忽略（旧的“单用例达标”规则用） |
| `SDC_DETECT_LIMIT` | `0` | 每个类别最多运行几个用例，0 表示不限 |
| `SDC_DETECT_OUT` | `./sdc-detect-<日期时间>` | 结果目录 |
| `SDC_DETECT_MANIFEST` | 随脚本/仓库清单 | 源码清单路径覆盖 |
| `SDC_DETECT_SKIP_FUZZING` | 空 | 设为 `1` 时不运行 sdc-fuzzing |

其余参数（`SDC_DETECT_LIST_FILE`、`SDC_DETECT_EXTRA_ARGS`、`SDC_DETECT_FUZZ_CMD`、`SDC_DETECT_FEATURES`）
运行 `bash scripts/run/sdc_detect.sh --help`（或不传任何参数）查看英文帮助。

### 单独运行 adaptive 系列的全部组合

adapt 系列的每个用例都支持测试模式：按组合编号的顺序，每个组合在全部核上运行一段时间，到时换下一个组合，
所有组合运行完后空转。把每个组合的时间设为 300 秒：

```console
ADAPTIVE_MEM_SDC_MODE=test ADAPTIVE_MEM_SDC_TEST_SLICE=300 \
    ./builddir/sdcshield --quality=-1 -e adaptive_mem_sdc -t 16200000 -Y -o adaptive_mem_sdc.yaml
```

6 个用例依次运行，共 318 个组合，合计约 26.5 小时：

| 用例 | 组合数 | 环境变量前缀 | 运行时长 `-t`（毫秒） |
|---|---|---|---|
| `adaptive_mem_sdc` | 54 | `ADAPTIVE_MEM_SDC` | 16200000 |
| `adaptive_ldp_stp` | 54 | `ADAPTIVE_LDP_STP` | 16200000 |
| `adaptive_l3_sdc` | 21 | `ADAPTIVE_L3_SDC` | 6300000 |
| `adaptive_ldp_stp_intr` | 27 | `ADAPTIVE_LDP_STP_INTR` | 8100000 |
| `adaptive_ldp_stp_intr_l2` | 27 | `ADAPTIVE_LDP_STP_INTR_L2` | 8100000 |
| `adaptive_ldp_stp_0203` | 135 | `ADAPTIVE_LDP_STP_0203` | 40500000 |

运行其他用例时，把命令里的用例名、环境变量前缀和 `-t` 换成表里对应的值。

- **`-t` 的单位是毫秒**，必须大于“组合数 × 300 秒”，否则运行不完所有组合。
- **要带 `--quality=-1`**：`adaptive_ldp_stp_0203` 是 BETA 级别，不带这个参数时 sdcshield 会跳过它并当作通过。
- **检出即停**：加上 `-F` 后，任何一个核报错，sdcshield 就停止运行。结果文件里 `result: fail` 或 `result: crash`
  的那条记录带有出错的组合标签（例如 `combo#36`），把它记下来。
- 每个组合在全部核上同时运行；想减少占用的核，用 `--cpuset` 指定。

### 再运行 FARRON

FARRON 巡逻时的顺序与这里相同：活跃级 → adapt 系列 → 基础级。三者都没有检出，并且这台机器的 OS 日志和内核日志里的
panic 记录达到 2 条（可以用 `generate_min_panics` 修改）时，FARRON 调用 sdc-fuzzing 生成新用例。
生成的用例只有在检出测试里证明有效（5 分钟内报错 3 次或更多）、写进了 adapt 名单之后，FARRON 才会在巡逻里运行它。
用本脚本做过离线检测之后如果要再运行 FARRON，在 `farron/farron.conf` 里设置 `adapt_enabled = false`，
免得重复运行 adapt 系列。FARRON 的用法见 `farron/README.md`。

## 运行测试

```console
./builddir/sdcshield --list-tests                        # 列 PROD 用例（默认）
./builddir/sdcshield -e zstd19 -t 5000                   # 单测试，5 秒，全核
./builddir/sdcshield -e zstd19 -t 5000 -n 1             # 单线程，确定性口径（回归标准命令）
./builddir/sdcshield --quality=0 -e arm64_sdc -t 5000   # 跑 BETA 用例
./builddir/sdcshield --quality=-1 -e eigen_svd_jacobi   # 跑 SKIP 用例
./builddir/sdcshield -l                                  # 用例 + 描述 + 分组
./builddir/sdcshield --list-groups                       # @compression / @ipsec / @math
./builddir/sdcshield --dump-cpu-info                     # CPU + 特性 + 拓扑 + SVE/SME 向量长度(aarch64)
./builddir/sdcshield --on-crash=context -e selftest_sigsegv -vv   # 崩溃回溯
./builddir/sdcshield --fatal-skips ...                   # skip 也按致命处理（不静默吞掉）
./builddir/sdcshield --auto-mdim -e eigen_svd_double     # eigen 恢复内存×时间联合自适应（默认固定维度 300）
```

`--dump-cpu-info` 在 aarch64 额外输出 **SVE/SME 向量长度**（per-thread 运行量，与进程级 feature 位图独立，见 `docs/architecture.md`）。`scripts/run/` 狩猎脚本遵循**失败留证**口径：逐用例 `-o` 落盘 YAML + `--fatal-skips`，日志一律保留供事后审计——`exit_rc=0` 但日志含 `miscompare` 记为 `sdc_log`，不误报为 `pass`。

### Test knob（`-O`，运行期测试参数）

部分测试支持**运行期参数旋钮**——不重编译即可改变矩阵尺寸、工作集大小、压缩级别等压力参数，参数值写入 YAML 日志（可复现）。语法：`-O <测试ID>.<参数名>=<值>`（可重复传多个）。

```console
# 默认内存自适应档 → 4096 档（806MB 工作集，压到 DRAM/NUMA 远端域）
./builddir/sdcshield -e openblas_dgemm -O openblas_dgemm.mdim=4096 -t 30m

# 形态扫谱：转置组合 + β 读改写路径
./builddir/sdcshield -e openblas_zgemm -O openblas_zgemm.transab=3 -O openblas_zgemm.beta_permille=500 -t 15m

# ipsec 载荷 1024B→16MB：AES/3DES/SHA 数据路径从 L1 压到 DRAM（46 个 NEON ipsec 用例同款参数名 .datasize；24 个 SVE 变体为 .data_size——7 个 CMAC/XCBC/GCM 变体同域 1024..16MB，17 个 HMAC/SHA2 变体域 1024..1900/1830 受 HMAC 组装缓冲约束）
./builddir/sdcshield -e ipsec_aes128_cbc_hmac_sha1_sse -O ipsec_aes128_cbc_hmac_sha1_sse.datasize=16777216 -t 5000

# SLEEF 足迹扩到 6MB（默认内存自适应；显式 262144 元素 ≈ 6MB）
./builddir/sdcshield -e sleef_neon -O sleef_neon.nelems=262144 -t 30m

# FFT 走 Bluestein 质数路径（默认 4096 是纯 radix-4/2）
./builddir/sdcshield -e pocketfft_fft -O pocketfft_fft.n=4099 -t 15m
```

**两个易错点**：① 必须带测试 ID 前缀——框架以 `<测试ID>.<参数名>` 为查找键（`framework/test_knobs.cpp`），裸 `-O mdim=4096` 会被**静默忽略**并回退默认值（`-v` 可核对实际生效值）；② 越界行为按测试分两种：openblas/sleef/eigen SVE 族**告警并 clamp**（非致命），`zlib_isal.level`、`pocketfft_fft.n` 等仍 **fail-loudly**（静默 clamp 会跑出操作员没要的 match-finder 相位）。

当前支持 knob 的测试全集（越界行为：标注 clamp 的为告警取整/钳制，其余 fail-loudly）见 [docs/test-knobs.md](docs/test-knobs.md)——仍无 knob 的测试（`isal_crc*`×10 等）参数为编译期常量，其参数审查记录已随 31f6a99e 清理出库（git 历史 `31f6a99e^` 可取回）。

**Eigen 默认维度**：47 个 eigen 测试 ID 中除 `eigen_gemm_double_ab_split` 外的 46 个默认矩阵维度为**固定 300**（钳到各用例 `[lo, hi]`；`eigen_gemm_double_max_arm_sve2` 下限 1024 故默认实际 1024），`--auto-mdim` 启用内存×时间联合自适应；优先级链（`-O` / env > `--quick` > 固定 300 > `--auto-mdim`）与两个例外见 [docs/test-knobs.md](docs/test-knobs.md)。

**Eigen SVD**：`eigen_svd_cdouble` 跑在 NEON 后端；`eigen_svd_cdouble_sve` 跑在 SVE 向量后端（vendored Eigen 5.0.1 已补 `PacketXd`/`PacketXcd` double 与 complex<double> packet 全套）。Eigen packet 定宽、VLA 语言级不可编译，故全部 14 个走 Eigen 库的 SVE 用例——既有 2 个（`eigen_gemm_double_max_arm` GEMM 与 `eigen_svd_cdouble_sve` SVD）+ 2026-11-03 `feat/eigen-sve-unification` 新增 12 个（BDCSVD×4、JacobiSVD×4、GEMM×4，per-tier body 样板统一收敛于 `tests/cpu/eigen_svd/sandstone_eigen_sve_dispatch.h` dispatcher 框架）——payload 均**逐档各编一份**（128/256/512/1024 四档，独立 Eigen 命名空间 + `-msve-vector-bits=n`），dispatcher 运行时按框架 pin 后的**实际**档位函数指针分派；pin 不可用诚实 SKIP，读回不符 FAIL（`eigen_svd_bidiag_sve` 为自写 Householder 真 VLA 负载、不属此分派，已 2026-11-02 退役）。复数 SVD 1024 档自 2026-11-01（issue #410）启用——ptranspose scatter 修复链与 gem5 证据见[Eigen 测试内幕](docs/coding/eigen-tests-internals.md)。eigen 用例默认矩阵维度为固定 300（钳到各用例区间），`--auto-mdim` 恢复内存×时间联合自适应；口径与优先级链见 [docs/test-knobs.md](docs/test-knobs.md)。

## 架构支持

| 架构 | 状态 | 说明 |
|---|---|---|
| ARM64（AArch64） | ✅ 全支持 | Kunpeng 920、通用 ARMv8.1+ |
| x86-64 | 参考架构 | Intel 原始代码路径，移植中不动 |

ARM64 能力：CPU 特性检测（FP/NEON/CRC32/Crypto/SVE/SVE2）、拓扑检测（ACPI PPTT/sysfs/device tree）、SDC 检测（EDAC ECC、CRC32/CRC64）、SIMD（NEON 128 位 + 256/512 仿真）、RAS/ECC（EDAC/ACPI APEI）。

## 延伸

- 交付文档：[方案设计](docs/deliverable/solution-design.md) · [接口参考](docs/deliverable/interface-reference.md) · [测试报告](docs/deliverable/test-report.md) — 鲲鹏 920 系列平台的 SDC 检测方案设计（主体流程的双环迭代与 sdc-fuzzing 的两个反哺闭环）、鲲鹏 920 与鲲鹏 920B 两类处理器的配置与运行方法、三台机器上的实测结果
- [PR 检视-修复闭环手册](docs/build-deploy-pr-ci/pr-loop.md) — 会话内 agent 自动化：push 自动开 PR → 五 bot 检视（四外部 SaaS + 本地无头 claude）→ subagent 批判性处置修复 → 循环闭环 → merge 交接（引擎 PR 由夜间 pipeline merge 门自动 squash；用户非 docs PR 人工；引擎 `scripts/pr_loop.py` + `scripts/pr_local_review.py`，双端入口 `/pr-loop` 与 `.trae/rules/pr-loop.md`）
- [task-loop 无人值守任务闭环手册](docs/build-deploy-pr-ci/task-loop.md) — CI 红/main 审查/会话/手建 issue → agent-task 队列 → headless agent 修复/实现 → PR → 检视闭环 → merge 门（引擎 PR 六门槛自动 squash；用户非 docs PR 人工）（引擎 `scripts/task_loop.py`，nightly pipeline cron `0 23`、23:00–09:00 三泳道 + merge 门 + 软停，标签协议/泳道槽位/熔断/kill switch/部署 runbook；会话命令 `/dev-loop`；`ci_triage.py` 为过渡薄壳，历史手册见 [ci-triage.md](docs/build-deploy-pr-ci/ci-triage.md)）
- [编写测试指南](docs/coding/writing_tests.md) — 框架处理了测试生命周期、线程模型、CPU 特性识别、RNG 等样板代码
- [离线构建依赖与排坑](docs/build-deploy-pr-ci/offline-build-dependencies.md) — 完整依赖树、版本管制、坑点
- [SDC 前沿研究综合](docs/paper/SDC_RESEARCH_for_SDCShield-负载设计.md) — 31 篇 SDC 文献（SOSP/HPCA/ISCA/MICRO/ASPLOS 等，2003–2026）系统性总结，负载设计与 vendored 依赖库选型依据
- [SDC 学术综述报告](docs/paper/SDC_ACADEMIC_SURVEY_CN.md) — 53 篇论文全文精读（笔记在 `docs/paper/ref-paper-fullread-digest/`）写成的分类学综述：核心特征/根因/故障模式/检测/处理五层分类学，学术界×产业界对比、合作生态与全栈×全生命周期启示
- [贡献指南](CONTRIBUTING.md) · [行为准则](CODE_OF_CONDUCT.md)
