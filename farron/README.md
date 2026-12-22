# farron —— 运行时 SDC 守护系统（使用说明）

`farron`（仓库顶层的 `farron/` 目录）是在应用运行期间不停检测 CPU 静默数据损坏（SDC）的守护程序。
**应用运行在可靠核上，检测用例按优先级定期巡逻，温度越界时自动降低测试负载，发现新错误时触发深度诊断，最后由健康分析决定是只屏蔽缺陷核，还是让整颗处理器退役。**

设计依据是 2026 年 9 月到 10 月在一台 128 核机器上对 122 号缺陷核的实测：39 个用例能检出这个缺陷，累计 300 多次真实检出。
设计与流程的完整说明（含实测数据）见同目录的 `DESIGN.md`。

## 它做什么

1. **可靠资源池**：把核分成可靠、可疑、缺陷、已屏蔽四种状态。可靠核的名单写到状态文件里，供应用和编排脚本使用。
2. **定期测试**：每一轮巡逻按下面的顺序轮流运行 SDCShield 的用例，可疑级（曾经在某个核上报错的用例）始终排在最前面。
   一次定期测试让可靠池里的全部核同时运行同一个用例。顺序是：
   1. 先探测机器支持哪种指令集。有 SVE2 先用 SVE2 类的用例；没有 SVE2、有 SVE 先用 SVE 类的用例；
      连 SVE 也没有，先用 NEON 类的用例。NEON 类都没有检出，再用非 SIMD 类的用例。这四种类别合起来是活跃级。
   2. 活跃级都没有检出，用 adapt 系列的全部用例（配置 `adapt_enabled = false` 时跳过这一步）。
   3. 还没有检出，用基础级的用例。
   4. 以上都没有检出，并且这台机器的 OS 日志和内核日志里的 panic 记录达到 `generate_min_panics` 条（默认 2 条）时，
      调用 sdc-fuzzing 根据这些记录生成新的用例。生成的用例先做检出测试：在全部核上最多运行 5 分钟，统计报错次数；
      5 分钟内报错 3 次或更多的用例被写进 adapt 系列名单，从下一轮巡逻开始运行。没有达到的用例不运行。
      panic 记录不到这个数时不生成，继续巡逻，下一轮结束后再判断。
3. **温度控制**：定期采样温度并维护一条自适应的温度边界。最新温度超过边界时降低测试负载（停止当前测试、暂不发起新测试），温度回落后自动恢复。
4. **可疑状态**：定期测试发现某个核报错，就把「这个用例、这个核」标记为可疑级并保存下来，然后对这个核做深度测试。
5. **健康分析**：深度测试再次报错就判定为缺陷核。缺陷核少于 2 个时只屏蔽缺陷核，其余的核回到可靠池；2 个或更多时判定整颗处理器退役。
6. **日志预筛**：查看内核日志和崩溃转储里的内核日志。某个核的报错次数达到阈值时，不运行测试就把它移出可靠池并做深度测试。

## 需要什么

- Python 3。只用标准库，不需要安装第三方包。
- sdcshield 程序。默认使用仓库里构建出来的 `builddir/sdcshield`，构建方法见仓库根目录的 README。
- 温度来源，二选一：
  - `ipmi`：通过 `ipmitool` 读取 CPU 温度，需要能以 root 身份运行 `sudo ipmitool sensor list`；FARRON 启动时会自动识别 CPU 的温度传感器并把名字打印出来，识别不到时用 `ipmi_sensors` 指定；
  - `tz`：读取一个 thermal_zone 温度文件。
- 可选：崩溃转储目录，供日志预筛使用。
- 可选：仓库里的 sdc-fuzzing（已经在仓库里，不需要另外安装），供所有现成的用例都没有检出、并且日志里的 panic 记录够数时生成新用例。

随附的用例名单（`Testcase_Pool.md`）收录了 110 个用例，按使用的指令分成四类：
SVE2 类 3 个，SVE 类 40 个，NEON 类 43 个，非 SIMD 类 24 个。其中 97 个是三台机器上真实检出过 SDC 的用例，
另外 13 个是按用户 2026-12-21 的要求加入的，没有检出记录（名单见 `Testcase_Pool.md` 附一）。每台机器只运行自己支持的类别；
换到别的机器时，可以按 `Testcase_Pool.md` 里的格式加入那台机器上能检出缺陷的用例。

离线检测和压测的整体运行方法见仓库根目录 README 的「压测的整体运行方法」；FARRON 巡逻的顺序与它相同。

## 准备配置

```console
cp farron/farron.conf.example farron/farron.conf
```

然后按机器修改 `farron/farron.conf`，通常需要看这几项：

| 配置项 | 说明 |
|---|---|
| `total_cores` | 处理器核数。留空则取系统报告的核数 |
| `known_faulty` | 已经确认有缺陷的核。这些核不进入可靠池，并且计入缺陷核的个数。没有就留空 |
| `sdcshield` | sdcshield 程序的位置，可以写绝对路径，或相对仓库根目录的路径 |
| `temp_source`、`tz_path` | 温度来源。用 `ipmi` 时把 sudo 口令放在环境变量 `FARRON_SUDO_PASSWORD` 里 |
| `vmcore_dir` | 崩溃转储目录。没有就留空，这时只扫描本次启动以来的内核日志 |

`farron.conf` 记录的是本机的情况，已经在忽略列表里，不会被提交到仓库。全部配置项见下文「配置项」。

## 运行

以下命令在仓库根目录执行。除特别说明外，在其他目录下执行也可以。

| 命令 | 作用 | 写入位置 |
|---|---|---|
| `python3 farron/selftest.py` | 自检：48 项单元与集成测试 | 无（只用临时目录） |
| `python3 farron/farron.py demo` | 用合成的场景演示全过程：检出、可疑、深度测试、确诊、退役 | 无（只用临时目录） |
| `python3 farron/farron.py run --dry-run` | 干跑：读取真实温度、做真实的日志预筛，测试部分用模拟的引擎代替 | `farron/state/` |
| `python3 farron/farron.py run` | 真跑：调用 sdcshield 做定期测试，按 Ctrl-C 退出 | `farron/state/` |
| `python3 farron/farron.py run --conf 路径` | 使用指定的配置文件 | `farron/state/` |
| `python3 farron/farron.py status` | 查看核的状态和可靠池 | 只读 `farron/state/` |
| `python3 farron/farron.py report-error --core N` | 应用报错接口：把核 N 置为可疑 | `farron/state/pending_events.json` |
| `python3 farron/farron.py perf --hours H` | 性能实测：连续运行 H 小时，统计检出轮数和开销 | `farron/state_perf/` |
| `python3 farron/monproc.py 输出.csv [间隔秒]` | 按进程类别统计 CPU 占用 | 指定的 CSV 文件 |

### selftest

修改过 farron 的代码之后都要运行一次：

```console
$ python3 farron/selftest.py
Ran 37 tests in 4.2s

OK
```

### run

```console
$ python3 farron/farron.py run --dry-run    # 先干跑，确认温度和日志预筛正常
$ python3 farron/farron.py run              # 再真跑
```

真跑时，一次定期测试是这样执行的：

```console
<sdcshield> --quality=-1 --cpuset=<可靠池里的全部核> -e <用例> -t <时长毫秒> -o <结果文件>
```

也就是可靠池里的全部核同时运行同一个用例。深度测试则只在可疑的那一个核上运行。每次运行的
结果文件和控制台输出成对保存在 `farron/state/runs/` 里，可以事后复查。
运行时带上 `--quality=-1`：名单里有不少用例属于 BETA 级别，不带这个参数时 sdcshield 会把它们当作通过而不运行。
一次运行没有报错信号时，最多运行「测试时长加 15 秒」；有报错信号时，farron 会等这次运行自己结束（最多 120 秒），
因为报错发生在哪个核上要等运行收尾时才写进结果文件。

一轮巡逻里所有用例都没有检出时，farron 先让 sdc-fuzzing 统计这台机器的 OS 日志和内核日志里有多少条 panic 记录
（致命记录与可幸存记录之和）。记录数达到 `generate_min_panics` 条（默认 2 条）时，才调用 sdc-fuzzing 生成新的用例；
不到这个数时不生成，继续巡逻，下一轮结束后再统计。启动信息里会写明统计到的记录数。

生成的用例只有在检出测试里证明有效（时间窗内报错达到 `sdc-fuzzing` 的门槛，默认 5 分钟内 3 次）、并被写进
`Testcase_Pool.md` 的 adapt 系列名单之后，farron 才会运行它；sdc-fuzzing 结束时 farron 会重新读取名单。
没有证明有效的生成用例不会被运行。

统计和生成都需要能读到内核日志（通常要有 root 权限）。没有 root 权限时，一部分日志读不到，统计出来的记录数会偏少；
一条也读不到时不会生成用例。统计没有成功时，这一轮不生成，farron 在下一轮巡逻结束时再试。
两次生成之间至少间隔 `generate_cooldown_s` 秒。统计和生成的过程里，farron 不发起别的测试。

干跑时可以在 `farron/state/synthetic_temp.txt` 里逐行写上温度，farron 会循环使用这些温度，不读取真实温度。

启动时 farron 会把用例名单与 sdcshield 在本机能运行的用例核对一遍。名单里本机不能运行的用例会报告出来并跳过。

### status 与 report-error

```console
$ python3 farron/farron.py status
== state.json ==
...
== reliable_pool（127 核）==
0 1 2 3 ...
$ python3 farron/farron.py report-error --core 7
已登记：核 7 异常（守护循环将消费并进入可疑状态）→ .../state/pending_events.json
```

`status` 只查看 `state/`，不看性能实测的 `state_perf/`。性能实测的结果在 `state_perf/PERF_RESULT.txt`。

### perf

```console
$ python3 farron/farron.py perf --hours 5
$ python3 farron/farron.py perf --hours 3 --deep-ms 30000
```

`perf` 是用来实测检出速度和开销的运行方式，与 `run` 有三点不同：已知故障核也放进可靠池，作为检测目标；
深度测试默认每个用例 30 秒；一个核被确诊后，把它重新放回可靠池，从头再来一次。
所以 `PERF_RESULT.txt` 里的内容不能当作守护结论来读。

### 与应用配合

farron 不直接修改应用的运行状态，它通过状态目录里的文件与外界沟通：

| 文件 | 含义 | 用法 |
|---|---|---|
| `state/reliable_pool.txt` | 可靠核的名单，一行，用空格分开 | 应用或编排脚本用它设置进程可以使用的核 |
| `state/derating.flag` | 存在即表示正在降载 | 应用可以据此降低自己的负载，帮助温度回落 |
| `state/pending_events.json` | 应用上报的异常 | 通过 `report-error --core N` 写入 |

「屏蔽缺陷核」和「整颗处理器退役」都是 farron 给出的判定：被屏蔽的核不再出现在可靠池里；
判定退役之后 farron 停止一切测试调度。之后的处置（例如让核下线、更换处理器）由运维人员决定。

## 配置项

| 配置项 | 没有填写时 | 说明 |
|---|---|---|
| `total_cores` | 系统核数 | 处理器核数 |
| `known_faulty` | 空 | 已确认有缺陷的核，用空格分开 |
| `sdcshield` | `builddir/sdcshield` | sdcshield 程序，相对仓库根目录 |
| `state_dir` | `state` | 状态目录，相对 `farron/` |
| `pool_md` | `Testcase_Pool.md` | 用例名单，相对 `farron/` |
| `temp_source` | `tz` | `ipmi` 或 `tz` |
| `ipmi_sensors` | 空 | 一般不用填：启动时自动识别名字里带 CPU 的温度传感器，取其中最高的读数。识别不到时，把 `sudo ipmitool sensor list` 里要读取的传感器名字写在这里，用逗号分开 |
| `tz_path` | `/sys/class/thermal/thermal_zone0/temp` | `tz` 方式读取的文件 |
| `cadence_s` | 5 | 采样周期（秒） |
| `window_size` | 36 | 滑动窗口的样本数 |
| `boundary_init` | 70.0 | 初始温度边界（°C） |
| `base_ms` | 300000 | 定期测试的基础时长（毫秒）。实际时长在它的 0.5 到 2 倍之间，随温度调整 |
| `deep_ms` | 600000 | 深度测试时每个用例的时长（毫秒） |
| `logscan_enabled` | true | 是否启用日志预筛 |
| `logscan_threshold` | 3 | 同一个核的报错达到这个次数，就移出可靠池 |
| `logscan_interval_s` | 600 | 日志预筛的间隔（秒） |
| `vmcore_dir` | 空 | 崩溃转储目录 |
| `generate_enabled` | true | 所有现成的用例都没有检出、并且日志里的 panic 记录够数时，是否调用 sdc-fuzzing 生成新用例 |
| `generate_min_panics` | 2 | 日志里的 panic 记录达到多少条才生成新用例 |
| `generate_cooldown_s` | 21600 | 两次调用 sdc-fuzzing 之间至少间隔的秒数 |
| `generate_timeout_s` | 7200 | 一次调用 sdc-fuzzing 最多运行多少秒 |
| `perf_watch_core` | 空 | 只用于 `perf`：这个核不在线时停止实测 |
| `adapt_enabled` | true | 巡逻中是否运行 adapt 系列。用离线检测脚本（`scripts/run/sdc_detect.sh`）运行过 adapt 系列后，设为 `false` 以免重复 |

`farron.conf.example` 里给出了每一项的示例和说明。

## 状态目录

| 目录 | 属于 | 内容 |
|---|---|---|
| `farron/state/` | `run` | `state.json`（可疑级标记）、`corestate.json`（每个核的状态）、`reliable_pool.txt`、`derating.flag`、`pending_events.json`、`runs/`（每次测试的结果文件和控制台输出）、`sdc-fuzzing.log` 与 `sdc-fuzzing-<时间>/`（调用 sdc-fuzzing 的日志和它的输出） |
| `farron/state_perf/` | `perf` | 同上，另有 `farron.log` 和 `PERF_RESULT.txt` |

## 判定规则

1. **什么算检出**：结果文件里出现 `result: fail` 或 `result: crash`、`level: error`、`exit: fail` 或 `exit: crash`，
   或者控制台输出里出现 `E> `，任何一项出现即为检出。进程的退出码只作为附带信息：
   因超时被结束、又没有产生上述任何一种信号的运行，不算检出。
2. **报错归到哪个核**：从结果文件的线程记录里找出状态为失败的记录，取其中记载的处理器编号。
3. **已知故障核计入缺陷核的个数**：配置里 `known_faulty` 列出的核不进入可靠池，同时计入缺陷核的个数。
   在那台 128 核机器上，122 号核就属于这种情况，所以任何新的核一旦被确诊，缺陷核就是 2 个，判定为退役。
4. **可疑级标记一直保留**：即使深度测试全部通过，曾经检出过的「核、用例」组合仍然保持最高优先级。
   依据是实测中同一个用例隔了几天又能检出，说明缺陷的活跃程度随时间变化。
5. **深度测试期间不进行定期测试**；深度测试同样受温度控制。
6. **日志预筛能做什么**：崩溃转储的内核日志里，Oops 附近的 `CPU: N` 行可以直接归到具体的核。
   它的边界是：大多数 SDC 不会在内核日志里留下记录。预筛是一条省去测试的快速线索，不能代替测试。

## 局限与注意事项

- **没有检出不代表没有缺陷。** 实测中能否检出主要取决于缺陷当时是否活跃，以及处理器所在的频率档位。
  在 1.8 GHz 的频率下做过 3 小时的共跑实验，一次也没有检出；而在其他条件下，同样的时长可以检出多次。
- **深度测试只在可疑的那一个核上运行。** 在另一台机器（缺陷核是 179 号）上做过的对照实验表明，
  那里的缺陷只有在整颗处理器插座的核同时运行同一个用例时才能检出，单个核运行时检不出。
  对这一类缺陷，深度测试可能全部通过。这时该核会回到可靠池，它的可疑级标记仍然保留，定期测试会继续优先照顾它。
- **读不到温度时 farron 不推进任何测试。** 连续一分钟读不到温度时它会给出提示。
  用 `ipmi` 方式需要能运行 `sudo ipmitool`，并且把 sudo 口令放在环境变量 `FARRON_SUDO_PASSWORD` 里。
- **定期测试会占用可靠池里的全部核**，与它共用这些核的应用按分时方式让出相应的处理器时间。
  实测（与压力工具 stress-ng 同时运行 3 小时，压力工具占满 128 核）：farron 平均占用约 31.5% 的处理器时间，
  压力工具的吞吐相应保留约 68.5%，它每个操作的执行效率没有下降。
- `examples/run-coperf-3h-20261026.sh` 是在那台 128 核机器上做共跑实验时使用的编排脚本，其中写死了那台机器的条件，只能作为参考。

## 验证记录

- 2026-10-25 至 10-28（原机器，128 核，缺陷核 122）：自检 23 项通过；`demo` 全过程正确；
  `perf` 独立运行 5 小时、与 stress-ng 共同运行 3 小时；`run --dry-run`、`status`、`report-error` 正常。
  当时的 `run` 真跑没有在机器上运行过。
- 2026-12-20（交付版 sdcshield，128 核机器，缺陷核 122）：
  - 自检 31 项通过；`demo`、`status`、`report-error` 正常；温度用 `ipmi` 和 `tz` 两种方式都能读到。
  - `run --dry-run` 正常。启动时核对出名单里的 59 个用例全部可用；日志预筛从 3 份可读的崩溃转储里
    把 6 次报错归到 122 号核。
  - `run` 真跑 150 秒：在 127 个可靠核上依次运行了 6 个用例，全部通过。这是 `run` 真跑第一次在机器上运行。
  - 用 sdcshield 自带的注错开关制造真实的报错，走完了全过程：定期测试检出报错并找出报错的核
    （0、32、64、96 号），对 96 号核做深度测试再次报错，判定为缺陷核；加上已知的 122 号核，
    缺陷核共 2 个，结论是整颗处理器退役。
  - 这次实测发现并修复了原版的四个问题，它们都会让「检出」之后的过程无法进行：
    发现报错信号后过早结束 sdcshield，加上外层限时太短，结果文件里读不到报错的核；
    把线程的序号当成了处理器的编号；结果文件对齐编号时多出的空格让编号读不到；
    用例名单的路径依赖启动时所在的目录。
- 2026-12-20（同上，活跃级扩充并按指令分级之后）：
  - 自检 36 项通过。
  - `run --dry-run`：探测到这台机器支持 SVE 和 NEON，巡逻顺序是 SVE 类 38 项、NEON 类 36 项、非 SIMD 类 23 项、
    adapt 系列 5 项、基础级 20 项；启动时核对出 97 个活跃级用例全部可用。
  - 确认了 `--quality=-1` 的必要性：BETA 级别的 `sync_gpr_burst` 不带这个参数时被跳过，带上之后才真正运行。
  - `run` 真跑（临时使用一个每类各一个用例的小名单）：按 SVE 类、NEON 类、非 SIMD 类、adapt 系列的顺序依次运行了 8 个用例，
    都没有检出；随后调用 sdc-fuzzing 生成新用例，到达设定的时限后停止，然后开始下一轮巡逻。
    sdc-fuzzing 完整生成一遍并让生成的用例进入下一轮巡逻，这一段只有模拟程序的测试覆盖，没有在机器上完整运行过。
