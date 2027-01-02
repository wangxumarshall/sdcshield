# 鲲鹏 920 / 920B / 920F / 950 接口参考

本文说明怎样在鲲鹏 920 / 920B / 920F / 950 处理器上使用 SDCShield、adaptive 系列测试、sdc-fuzzing 和 FARRON：每类处理器的配置、可以运行的用例、需要的环境变量，以及在这类处理器上要注意的事情。

- **鲲鹏 920（一号）**：4 颗处理器、共 192 个核，支持 NEON，不支持 SVE。
- **鲲鹏 920B（二号）**：2 颗处理器、共 128 个核，支持第一代 SVE，不支持 SVE2。
- **鲲鹏 920F**：支持 SVE2、SVE、SME（详情以现场探测为准）。
- **鲲鹏 950**：支持 SVE2、SVE，不支持 SME（详情以现场探测为准）。

文中标注“实测”的数据是 2026-12-20 在机器上直接查询得到的，其余来自项目文档。

| 组成部分 | 在仓库里的位置 |
|---|---|
| SDCShield（框架和测试用例） | `framework/`、`tests/`；构建出的程序是 `builddir/sdcshield` |
| adaptive 系列测试 | 源码在 `sdc-fuzzing/adaptive/`，和 SDCShield 的其他用例编译在同一个程序里 |
| sdc-fuzzing | `sdc-fuzzing/` |
| FARRON | `farron/` |

## 1. 两类处理器的配置

| 项目 | 鲲鹏 920（一号） | 鲲鹏 920B（二号） |
|---|---|---|
| 处理器 | 鲲鹏 920 | 鲲鹏 920 7270Z（实测） |
| 微架构 | TaiShan v110（处理器标识 0xd01，实测），ARMv8.2-A | 处理器标识 0xd02（实测） |
| 插槽数 × 每颗核数 | 4 × 48 | 2 × 64 |
| 处理器核总数 | 192（实测时有 1 个已确认的缺陷核被停用，在线 191 个） | 128（实测时全部在线） |
| 超线程 | 无 | 无 |
| L1 指令缓存 | 64 KB（每核） | 64 KB（每核，实测） |
| L1 数据缓存 | 64 KB（每核） | 64 KB（每核，实测） |
| L2 缓存 | 512 KB（每核） | 1.25 MB（每核，实测） |
| L3 缓存 | 8 个实例，每个 24 MB，由同一个 NUMA 节点的 24 个核共享；共 192 MB（实测） | 4 个实例，每个 56 MB，由同一个 NUMA 节点的 32 个核共享；共 224 MB（实测） |
| 内存 | 约 754 GB | 61 GB |
| NUMA 节点 | 8 个，每个 24 个核 | 4 个，每个 32 个核（实测） |
| 向量指令集 | NEON | SVE（第一代）、NEON |
| 不支持的指令集 | SVE、SVE2（实测） | SVE2（实测） |
| 操作系统 | openEuler 24.03 SP3 | openEuler 24.03 SP4 |
| 内核 | 6.6.0-145.3.23.154.oe2403sp3.aarch64 | 6.6.0-159.4.13.167.oe2403sp4.aarch64 |
| 调频 | 没有 cpufreq（实测） | 每个核有独立的调频策略，范围 400 MHz 到 2.9 GHz（实测） |
| 温度 | 操作系统里没有温度传感器（实测），要读 BMC | 可以读操作系统的温度文件，也可以用 `ipmitool` 读 BMC（实测两种方式都能读到） |

## 2. SDCShield 的命令行

构建方法见仓库根目录的 `README.md`。构建完成后，程序在 `builddir/sdcshield`。

| 参数 | 含义 |
|---|---|
| 不加参数 | 运行默认名单的用例，使用全部处理器核 |
| `-e 用例名` | 只运行指定的用例。写完整的用例名；名字里有 `*` 时按通配符匹配；可以重复给出，也可以用逗号分隔 |
| `--test-list-file 文件` | 运行文件里列出的用例，每行一个；文件里不能写通配符 |
| `--list-tests` | 列出当前会运行的用例，每行一个 |
| `--list-tests-isa` | 列出所有已编译用例的 ISA 元数据：`id<TAB>requires<TAB>min_vl_bits<TAB>quality`（含本机不可运行用例） |
| `-l` | 列出用例、说明和分组 |
| `--quality=级别` | 运行哪个级别的用例：`2`（默认）只有默认级别，`0` 包含默认和 BETA，`-1` 包含全部级别 |
| `-t 时间` | 每个用例运行多长时间。单位是毫秒，也可以加 `s`、`m`、`h` 表示秒、分、小时 |
| `-T 时间` | 整个程序至少运行多长时间 |
| `-n 数量` | 使用多少个线程 |
| `--cpuset=核` | 使用哪些处理器核，例如 `0-15` 或 `0,2,4` |
| `-F` | 任何一个核报错后立即停止 |
| `--fatal-skips` | 把跳过也当作失败 |
| `-o 文件` | 把结果写到文件 |
| `-Y` | 结果使用 YAML 格式 |
| `--dump-cpu-info` | 显示处理器型号、缓存、指令集和核的数量 |

### 用例级别

| 级别 | 怎样运行 | 含义 |
|---|---|---|
| 默认 | 不加参数 | 已经验证过的用例 |
| BETA | 加 `--quality=0` | 较新的用例，或者只在特定条件下有效的用例 |
| SKIP | 加 `--quality=-1` | 当前处理器不能运行，或者尚未实现的用例；运行时会被跳过并写明原因 |

注意：BETA 级别的用例不带 `--quality=0` 或 `--quality=-1` 时不会运行，sdcshield 会直接当作通过。

### 离线检测

按芯片型号运行 `bash scripts/run/sdc_detect.sh <920|920b|920f|950> [full]`（不带型号按 Features 自动识别）。
默认类别：920=NEON+eigen，920b=SVE+zlib，920f=SVE2+SVE+SME，950=SVE2+SVE+zlib；
`full` 跑该型号支持的全部编译用例并展开 adaptive 组合，源码树存在 sdc-fuzzing 时再跑兜底。
用例来自源码清单 `scripts/run/sdc_detect_manifest.tsv` 与二进制 `--list-tests-isa` 的交集，
报告会列出两者差集与 requires 不一致。每个用例最多运行 5 分钟，找到 5 个在 5 分钟内报错 10 次以上的用例就停止。
先运行 `bash scripts/run/sdc_detect.sh <型号> --dry-run` 可以只查看报告和将要运行的用例。
规则和可以调整的参数见 `README.md` 的「压测的整体运行方法」。

## 3. 在鲲鹏 920（一号）上运行

### 3.1 可以运行的用例

| 级别 | 数量 |
|---|---|
| 默认名单 | 655 |
| 含 BETA | 1023 |
| 含 SKIP 级 | 1027 |

这是 2026-12-20 的实测数字：main 分支（提交 `12cf39fb`）在这台机器上干净构建后，用 `--list-tests` 加对应的 `--quality` 参数数出来的。sdc-fuzzing 在这台机器上生成的用例放在工作区里，不入库；生成之后数量会相应增加。

这台机器不支持 SVE，SVE 相关的用例不在名单里。显式指定一个 SVE 用例时，它会被跳过并写明原因。

### 3.2 adaptive 系列

6 个用例共 318 个组合都可以运行。命令与环境变量见 `README.md` 的「压测的整体运行方法」和本文第 5 节。
名单里还可能有 sdc-fuzzing 生成、并在检出测试里证明有效的用例，它们按单个用例运行，不需要设置环境变量。

### 3.3 FARRON

- FARRON 会探测到这台机器支持 NEON，按 NEON、非 SIMD 的顺序使用活跃级用例。
- 活跃级用例共 110 个，按使用的指令分为 SVE2 类 3 个、SVE 类 40 个、NEON 类 43 个、非 SIMD 类 24 个。这台机器不支持 SVE，SVE2 类和 SVE 类的 43 个用例会被跳过，实际运行 67 个。
- 读温度要用 `ipmi` 方式，需要能以 root 身份运行 `sudo ipmitool sensor list`，并把 sudo 口令放在环境变量 `FARRON_SUDO_PASSWORD` 里。FARRON 启动时会自动识别这台机器的 CPU 温度传感器（实测识别到 `CPU1_TEMP`、`CPU2_TEMP`、`CPU3_TEMP`、`CPU4_TEMP`），不需要额外配置。

### 3.4 sdc-fuzzing

可以运行完整流程。这台机器的内核日志格式已经确认，实测结果见 `docs/deliverable/test-report.md`。

### 3.5 注意事项

- **同时运行的核数影响检出。** 部分缺陷只在大量核同时运行同样的负载时出现。
- **一个用例单独运行的时间不要太短。** `-t` 的单位是毫秒，`-t 300` 只有 0.3 秒。

## 4. 在鲲鹏 920B（二号）上运行

### 4.1 可以运行的用例

这台机器支持第一代 SVE，SVE 用例也在名单里。具体数量以 `--list-tests` 的输出为准。

### 4.2 adaptive 系列

6 个用例共 318 个组合都可以运行。其中 `adaptive_ldp_stp_0203` 的 135 个组合和 `adaptive_mem_sdc` 的 54 个组合，2026-12-20 在这类机器上逐个运行过，全部通过。

`adaptive_mem_sdc` 在这台机器上使用 NEON 引擎：它为 SVE 准备的引擎是整体按 SVE2 编译的，在这台机器上不能运行。

### 4.3 FARRON

- FARRON 会探测到这台机器支持 SVE 和 NEON，按 SVE、NEON、非 SIMD 的顺序使用活跃级用例。活跃级用例共 110 个，这台机器不支持 SVE2，SVE2 类的 3 个用例会被跳过。原来名单里的 97 个在这台机器上全部可用（2026-12-20 的验证记录）；后来加入的 13 个没有在这台机器上逐个验证过。
- 读温度可以用 `ipmi` 方式，也可以用 `tz` 方式。`ipmi` 方式读取的是名为 `CPU1 TACORE Temp` 和 `CPU2 TACORE Temp` 的传感器，取其中较高的一个（实测这台机器上有这两个传感器）；`tz` 方式默认读取 `/sys/class/thermal/thermal_zone0/temp`，路径可以在配置里修改（实测能读到，读数与 BMC 的读数接近）。

### 4.4 sdc-fuzzing

可以运行完整流程。这台机器的内核日志格式已经确认。

### 4.5 注意事项

- **SVE2 专有的指令在这台机器上是非法指令。** 自己另外编译的程序如果按 SVE2 编译，运行到 SVE2 指令时就会崩溃。SDCSHIELD 里需要 SVE2 的用例会先检查处理器的支持情况，不支持时跳过并写明原因。
- **调频会改变检出率。** 测试时建议把频率固定，并在报告里写明频率。

## 5. adaptive 系列的环境变量

每个 adapt 用例的环境变量由一个前缀和后缀组成。例如 `adaptive_mem_sdc` 的前缀是 `ADAPTIVE_MEM_SDC`，它的测试模式变量就是 `ADAPTIVE_MEM_SDC_MODE`。

| 用例 | 前缀 |
|---|---|
| `adaptive_mem_sdc` | `ADAPTIVE_MEM_SDC` |
| `adaptive_ldp_stp` | `ADAPTIVE_LDP_STP` |
| `adaptive_ldp_stp_0203` | `ADAPTIVE_LDP_STP_0203` |
| `adaptive_ldp_stp_intr` | `ADAPTIVE_LDP_STP_INTR` |
| `adaptive_ldp_stp_intr_l2` | `ADAPTIVE_LDP_STP_INTR_L2` |
| `adaptive_l3_sdc` | `ADAPTIVE_L3_SDC` |

| 后缀 | 含义 |
|---|---|
| `_MODE=test` | 测试模式：按默认顺序依次运行每个组合，每个组合运行 `_TEST_SLICE` 秒 |
| `_TEST_SLICE=秒数` | 测试模式下每个组合的运行时间，默认 600 |
| `_COMBO=编号` | 所有子进程只运行指定的组合 |
| `_VERIFY=1` | 每个子进程取下一个组合，用于快速检查所有组合 |
| `_COVFILE=文件` | 每个子进程往文件里写一行记录，包含它运行的组合 |
| `_KEY=名称` | 共享内存对象的名字后缀；每次运行用新的名字，可以避免和上一次运行互相干扰 |
| `_ORDER=排列` | 只对 `adaptive_mem_sdc` 和 `adaptive_l3_sdc` 有效：用指定的顺序代替默认顺序 |

不设置 `_MODE` 时是默认方式：每个组合运行 30 分钟，检出后停止。

注错开关用来故意弄错一个模块的结果，确认用例能检出。它们的名字与上表的前缀不完全相同，以这两行为准：

| 注错开关 | 作用 |
|---|---|
| `ADAPTIVE_LDP_STP_0203_INJ=1..5` | 依次破坏 `adaptive_ldp_stp_0203` 的一个模块：1 弄错槽位号，2 依赖装载只走一步，3 写入后弄脏目标，4 翻转异或结果的一位，5 求和时丢掉最后一个源 |
| `ADAPTIVE_MEM_SDC_0203_INJ=1..3` | 依次破坏 `adaptive_mem_sdc` 追加的三种访存方法：1 翻转 `xor2` 结果的一位，2 让 `chase` 只走一步，3 让 `gpr` 丢掉一个源 |

打开后用例必须报错，关闭后必须通过。

## 6. sdc-fuzzing 的命令行

在仓库根目录运行 `python3 sdc-fuzzing/sdc-fuzzing`。

| 参数 | 含义 |
|---|---|
| `--stage collect\|analyze\|generate\|all` | 运行到哪一步，默认 `all` |
| `--kdump-dir 目录` | 崩溃转储的目录，可以重复给出 |
| `--messages 文件` | 内核日志文件，可以重复给出 |
| `--input 路径` | 日志文件或目录，可以重复给出 |
| `--vmlinux 文件` | vmlinux 的路径，必须与 panic 时的内核版本相同 |
| `--repo 目录` | SDCShield 仓库的根目录，默认是当前目录 |
| `--out 目录` | 报告的输出目录 |
| `--no-verify` | 只生成用例，不做验证 |
| `--no-detect` | 通过验证后不做检出测试 |
| `--detect-min-fails 次数` | 检出测试里，5 分钟内报错多少次才算有效，默认 3 |
| `--detect-window 秒数` | 检出测试里每个用例的时间窗，默认 300 |
| `--no-add-to-pool` | 有效的用例不写入 adapt 名单 |
| `--force` | 记录分散在多个核上时仍然继续生成 |
| `--stores 次数` | 连续写入的次数，1 到 64，默认 4 |
| `--addr-checks 次数` | 地址比对的次数，1 到 64，默认 4 |
| `--compare-interval 秒数` | 结果比较的间隔，默认 20 |

## 7. FARRON 的命令行与配置

在仓库根目录运行。

| 命令 | 作用 |
|---|---|
| `python3 farron/selftest.py` | 自检 |
| `python3 farron/farron.py demo` | 用合成的场景演示全过程 |
| `python3 farron/farron.py run --dry-run` | 干跑：读取真实温度，测试部分用模拟代替 |
| `python3 farron/farron.py run` | 运行，按 Ctrl-C 停止 |
| `python3 farron/farron.py status` | 查看各个核的状态和可靠核的名单 |
| `python3 farron/farron.py report-error --core N` | 应用报错接口：把 N 号核置为可疑 |
| `python3 farron/farron.py perf --hours 小时` | 性能实测 |

第一次使用时，把 `farron/farron.conf.example` 复制为 `farron/farron.conf`，再按机器修改。

| 配置项 | 含义 | 默认值 |
|---|---|---|
| `total_cores` | 处理器核数 | 系统核数 |
| `known_faulty` | 已经确认有缺陷的核，用空格分开 | 空 |
| `sdcshield` | sdcshield 程序的位置 | `builddir/sdcshield` |
| `temp_source` | 温度来源：`ipmi` 或 `tz` | `tz` |
| `tz_path` | `tz` 方式读取的温度文件 | `/sys/class/thermal/thermal_zone0/temp` |
| `ipmi_sensors` | `ipmi` 方式读取的传感器名字，用逗号分开，取其中最高的读数。一般不用填，FARRON 启动时会自动识别 | 空 |
| `boundary_init` | 初始温度边界，单位 °C | 70.0 |
| `base_ms` | 每个用例的基础运行时间，单位毫秒；实际时长在它的 0.5 到 2 倍之间，随温度调整 | 300000 |
| `generate_enabled` | 都没有检出、并且日志里的 panic 记录够数时，是否调用 sdc-fuzzing | true |
| `generate_min_panics` | 日志里的 panic 记录达到多少条才调用 sdc-fuzzing | 2 |
| `adapt_enabled` | 巡逻中是否运行 adapt 系列 | true |

## 8. 两类处理器上都要注意的事情

- **读 panic 记录通常需要 root。** sdc-fuzzing 要读的内核日志和崩溃转储多数只有 root 能读。没有 root 时，可以先用 sudo 把这些文件复制到自己有权读取的目录，再用 `--kdump-dir`、`--messages` 或 `--input` 指定。
- **FARRON 的 sudo 口令不要写进配置文件。** 口令只从环境变量 `FARRON_SUDO_PASSWORD` 读取。
- **FARRON 读不到温度时不会运行任何测试。** 连续一分钟读不到温度时它会给出提示。
- **sdc-fuzzing 第一次运行比较慢。** 新生成的用例加入构建后，大部分用例要重新编译，在一台 128 核的机器上大约需要十几分钟。
