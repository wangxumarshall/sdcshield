# 950 地址 bit 41 翻转复现方案

`bit41_dram_stream_arm` 用全机并发的 NEON 读改写负载拉高内存子系统压力。950 现场报告中，受影响物理核在这种压力下使用了异常内核地址。现场通过崩溃日志和故障地址定位 bit 41，用户态用例则用冷校验检查 32 位数据元素。源码里的 `<== BIT-41` 数据标签因位宽限制不可达。 [用例源码](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp) · [用例来源 #874](https://github.com/wangxumarshall/sdcshield/issues/874)

## 现场实验如何找到激发条件

用例注释记录的是 2026 年 11 月的 Y002，配有两颗 950 7592C，共 192 个物理核、384 个逻辑 CPU，内核为 6.6.0-140。下表为源码和 issue #874 转述的现场结果。两处内容同源，本次可访问材料中未取得对应的原始 dmesg、vmcore 与带宽计数。 [现场记录](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L8-L37) · [用例来源 #874](https://github.com/wangxumarshall/sdcshield/issues/874)

| 负载及对照 | 报告结果 | 能支持的判断 |
| --- | --- | --- |
| 在受影响核上压异常入口，约 620 万次系统调用/秒、15 万次缺页/秒 | 20 分钟内无崩溃 | 高异常入口速率在该对照中不足以复现 |
| 单线程读写 4 MiB，工作集驻留 L3，约 36.8 GB/s | 累计约 65 TB 无崩溃 | 单核和缓存侧高吞吐在该对照中不足以复现 |
| 全机并发、单缓冲区流式读改写，约 94 GB/s | 149–185 秒发生崩溃 | 这是现场复现成功的流量形态 |
| 降低全机流式压力，约 72 GB/s，源码提到持续读第二个缓冲区的变体 | 20 分钟内无崩溃 | 复现对读写流量形态和压力敏感。两组观测不足以求出临界带宽 |
| 从 worker 集合排除逻辑 CPU 34、35，保留其余负载 | 408 秒后，受影响核上的 `auditd` 仍因坏栈地址相关故障崩溃 | 该核运行普通任务时也会受全机负载影响，激发负载与故障进程可以分离 |
| 约一万次用户态全量逐元素回读 | 未观察到数据不匹配，现场崩溃 FAR 被报告具有相同的 bit 41 差异 | 已观察签名集中在地址或指针的使用路径 |

全机并发让多核持续产生读流量和脏缓存行写回，给共享缓存、片上互连和内存控制器施压。复现与高强度的 DRAM/NoC 流量同时出现，并且崩溃集中在同一个受影响物理核。现场证据支持以全机内存子系统压力激发该核的边际故障。现有记录的带宽采样口径、频率、电压和温度条件不全，尚无法量化各因素贡献，也无法定位到 AGU、寄存器、LSU 或其他具体电路。 [负载设计与对照](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L21-L55)

## 用例如何生成持续的内存压力

| 环节 | 实现 |
| --- | --- |
| 调度 | 测试登记为 `TEST_QUALITY_PROD`。框架为选定逻辑 CPU 启动 worker 并绑定 CPU。`test_run(test, cpu)` 的 `cpu` 是框架内部编号，日志应通过框架拓扑映射到 OS CPU，再确定物理核和 SMT 伙伴。 |
| 内存布局 | 每 worker 用 `aligned_alloc(64, 4 MiB)` 各申请一份 `buf` 和 `gold`。384 worker 的热工作集为 **1.5 GiB**，加上 golden 共 **3 GiB**，另有框架开销。注释记录的整机 L3 为 192 MB。两份缓冲区均为线程私有。 |
| 初值 | 对每个元素生成 `uint32_t((i * 2654435761u) ^ (uint32_t(cpu) * 40503u))`，同时写入 `buf[i]` 和 `gold[i]`。模式由索引和 worker 编号确定，`-s` 不改变该用例的输入。 |
| 热循环 | 每次按地址顺序读取 16 字节，以 `vld1q_u32 → vaddq_u32 → vst1q_u32` 给 4 个 32 位 lane 分别加 1，再原址写回。相邻向量之间无累加依赖，每个 pass 遍历整个 `buf`，共 262,144 个向量。 |
| 定时 | 每轮最多 4 个 pass。每个 pass 前调用 `test_time_condition()`，结束后才递增 `applied`，避免退出时把未执行的 pass 计入。`.fracture_loop_count = -1` 保持同一次 `test_run` 的缓冲区和计时状态，显式指定 `--max-test-loop-count` 则会覆盖它。 |
| 冷校验 | 每轮结束后检查单调时钟，距上次检查达到 20 秒才扫描两份数据。到达时限时也只按这个条件校验，当前实现没有无条件收尾扫描。 |

表中注册和分配逻辑来自 [用例源码](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L88-L224)，绑核与定时来自 [框架运行路径](../../framework/sandstone_run.cpp#L799) 和 [fracture 配置](../../framework/sandstone_run.cpp#L2050)。

每个 pass 的源代码访存量为 4 MiB 读和 4 MiB 写。实际进入 DRAM 的流量还取决于缓存命中、写回和 NUMA 分布。热循环只扫 `buf`，将 `gold` 的读取移到约 20 秒一次的冷路径，保留现场有效的单缓冲区读改写形态。源码没有 PMU 或带宽采样逻辑，约 94 GB/s 来自现场记录。 [热循环与冷校验](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L138-L183)

在本次分析的源码版本 `52b88bce`，Meson 将用例列在共享基线源集，NEON 实现由 `__aarch64__` 守卫。非 AArch64 也注册该 ID，执行到 `test_run` 时报告占位原因并跳过。有效实现使用固定 128 位 NEON。 [构建接线](../../tests/cpu/meson.build#L118-L124) · [架构分支](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L189-L224)

## 现场如何判定发生了地址 bit 41 翻转

```text
全机持续 NEON 原位读改写
  → 共享缓存 / DRAM / NoC 高负载
  → 受影响核在访问内核地址时暴露异常地址
  → 内核记录 FAR、ESR、寄存器与栈现场
  → 从故障指令和对象范围重建期望地址，再比较完整 64 位 XOR
```

以源码给出的地址形式为例，下表使用具体低位演示计算。`0x0000_0200_0000_0000` 是从第 0 位起数的 `1ULL << 41`。真实现场判定时，先从 PC 上的故障指令、寄存器和对象范围独立推导预期有效地址，再与 FAR 做全宽比较。先翻转 FAR 的 bit 41 只能得到候选地址，仍需确认候选值与故障指令、栈或对象实际范围一致。 [现场地址模式](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L10-L37)

| 项目 | 64 位值 |
| --- | --- |
| 期望 VA（示例） | `0xffff_8000_1234_5678` |
| 异常 FAR（示例） | `0xffff_8200_1234_5678` |
| `FAR ^ 期望VA` | `0x0000_0200_0000_0000` |

`0x96000004` 和 `0x96000044` 都是当前异常级的数据中止，低 6 位的 DFSC 均为 `0x04`，即 level-0 translation fault。两者的 `0x40` 差异是 `WnR`，分别对应读和写。`Insufficient stack space` 是内核坏栈处理路径打印的文本，现场还需结合 FAR、SP、栈范围和回溯。`pgd=0` 提供当次页表诊断线索。单独出现这些错误码或文本时，仍缺少定位 bit 41 所需的地址对。 [Linux v6.6 ESR 定义](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/include/asm/esr.h) · [翻译故障解码](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/mm/fault.c) · [坏栈处理](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/kernel/traps.c)

采集端需要在被测机崩溃后仍能读取日志或转储。现场应把内核记录的 OS CPU 和 SMT 拓扑、进程名、FAR/ESR、PC/LR/SP、故障指令及栈范围与本轮 worker 集合、负载时长和带宽记录关联起来。这样可以区分普通崩溃与已核实的 bit 41 地址异常，也能复查出错任务是否参与压测。 [源码中的外部观测说明](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L57-L63)

## 用户态 golden 校验与结果口径

完成 `applied` 个 pass 后，逐元素计算 `want = uint32_t(gold[i] + applied)`，按模 `2^32` 与同一位置的 `buf[i]` 精确比较。实现使用 `uint32_t` 的 `!=`，每个元素的 32 位都参与比较，无容差或跨 lane 聚合。首次不匹配时记录 worker 编号、字节偏移、期望值、实际值及 XOR 后失败。字节偏移除以 4 后取模 4 可反算向量 lane。初始化时两份数据来自同一次计算，校验关注后续留在 `buf` 中且能与 `gold` 区分的错误。 [初始化及校验实现](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L138-L179)

当前标签判断存在确定的位宽问题。`got` 与 `want` 都是 `uint32_t`，`uint64_t(got ^ want)` 最大为 `0x00000000ffffffff`，与 `0x0000020000000000` 永远不相等。增加日志的十六进制打印宽度不会给 32 位数据引入地址位。应以 FAR 和独立重建的 64 位预期 VA 核对现场地址签名。冷扫描观测的 XOR 也可能因错误发生后继续执行加法而与初始翻转位不同。 [XOR 与标签条件](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L166-L179)

| 观察结果 | 判定 |
| --- | --- |
| 用例报 `mismatch` | 观测到用户态数据不一致。须结合偏移及上下文定位数据、地址、读回或参考值中的哪一条路径出了问题。 |
| 机器崩溃，现场地址对的 XOR 为 `1ULL << 41` | 预期地址经故障指令、对象或栈范围佐证后，可判为该次 bit 41 地址现象复现。 |
| 机器崩溃，现场缺少地址对 | 记录为异常待归因。 |
| 用例 `PASS`，未见对应崩溃 | 本次时间窗内未观测到签名。短于首次冷校验的运行也可能返回 `PASS`。 |

## 复现配置

复现原报告的负载形态时，现场需让目标逻辑 CPU 同时参与一个 slice，避免用 `-n` 降低并发或用 `--max-test-loop-count` 缩短循环。`--no-slicing` 处理 CPU 分组，`.fracture_loop_count = -1` 处理时间分段。由于片上流量依赖 CPU 掩码和内存放置，记录实际 worker 数、绑核和 NUMA 条件。以下为专用故障复现机上的全机时窗示例，300 秒是示例值。 [命令选项](../../framework/sandstone_opts.cpp#L1050-L1066) · [计时机制](../../framework/sandstone_run.cpp#L2050-L2064)

```sh
./builddir/sdcshield --no-slicing -e bit41_dram_stream_arm -t 300s
```

针对 34、35 的排除实验，源码注释中的 `--skip 34,35` 指原独立复现器。SDCShield 用 `--cpuset` 传入扣除目标核 SMT 伙伴后的完整逻辑 CPU 集合。做该对照时应记录崩溃 CPU 和负载 CPU 集合。 [原实验记载](../../tests/cpu/memory/access/bit41_dram_stream_arm.cpp#L27-L37) · [CPU 集合选项](../../framework/sandstone_opts.cpp#L271)

## 本次核对

在本机鲲鹏 920、AArch64 Linux 6.6.0-145.3.23.154.oe2403sp3，使用现有二进制 `sdcshield-c18419e8d0e2-dirty`，以 `--no-slicing -n 1 -e bit41_dram_stream_arm -t 22s` 运行。构建版本所指提交的用例文件与本文分析的源码 SHA-256 一致。反汇编确认热循环为 `ldr q0`、`add v0.4s`、`str q0`。实跑日志如下。

```text
- { test: bit41_dram_stream_arm, result: pass }
# Loop iteration 1 finished, average time 22044.4 ms, total 22044.4 ms
- { test: mce_check, result: pass }
exit: pass
```

本次实跑覆盖本机单线程正常执行。冷校验执行次数没有独立计数。950 全机带宽和地址 bit 41 崩溃签名的依据为上文所引的历史现场记录。
