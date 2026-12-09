# bit41_dram_stream_arm 的实现原理与 bit 41 激发能力

`bit41_dram_stream_arm` 用所有选定逻辑 CPU 持续执行 NEON 原位读改写，给共享缓存、片上互连（NoC）和内存控制器施加并发读写压力。设计依据是 950 故障机上的现场对照。全机流式约 **94 GB/s** 时，现场在 **149–185 秒**出现崩溃，故障虚拟地址被报告与预期地址恰差 bit 41。用例提供激发负载，同一签名由内核崩溃现场确认。用例内的 golden 检查用户态 32 位元素的回读值是否符合预期。 [用例源码与现场记录](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L8-L63)

## 实现原理与压力来源

```text
每个逻辑 CPU 上的 worker
  → 私有 4 MiB buf，沿地址顺序读 16 B、将 4 个 uint32_t 各加 1、原址写回
  → 连续扫完 buf，记录一个 pass，再从头扫
  → 约每 20 秒才读取 golden 并全量逐元素校验
```

1. **并发与工作集。** 框架为选定逻辑 CPU 分派并绑定 worker。每个 worker 分配两份 64 字节对齐的私有缓冲区，`buf` 与 `gold` 各 4 MiB。384 个 worker 的热工作集为 **1.5 GiB**，包含 golden 的缓冲区分配量为 **3 GiB**。现场记录的整机 L3 为 192 MB。单 worker 的 4 MiB 可在现场对照中驻留 L3，全机工作集则远超 L3 容量，持续扫写会产生大量缓存行填充和脏行写回。 [分配与循环](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L121-L164) · [绑核逻辑](../../framework/sandstone_run.cpp#L799)
2. **热循环保持读写密度。** 每次以固定 128 位 NEON 执行 `vld1q_u32 → vaddq_u32 → vst1q_u32`。一次加载与同一向量的加法、回写有数据依赖，不同向量之间没有共享累加值。4 MiB 对应 **262,144 组向量读改写**和 **1,048,576 次 32 位 lane 加 1**。每 worker 每个 pass 在指令层面请求 **4 MiB 读 + 4 MiB 写**。顺序访问与独立向量让多个访存操作有机会重叠，原位回写使缓存行持续变脏。这个循环的主要压力来自 load/store 与后续内存系统流量，计算部分是固定模式的整数加法。 [热循环](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L143-L164)
3. **持续施压，低频校验。** 每轮最多扫 4 个 pass，每次开始前执行 `test_time_condition()`，完整扫完才累计 `applied`。默认 `.fracture_loop_count = -1`，让同一次 `test_run` 持续到墙钟时限。计时以单调时钟为准，每轮末检查是否达到约 20 秒的校验间隔。这样热循环始终只有 `buf` 一条地址流，避免持续扫描第二份缓冲区改变读写比例。 [计时与冷扫描](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L109-L183) · [框架分段逻辑](../../framework/sandstone_run.cpp#L2050-L2064)

**每 pass 的 8 MiB 是指令请求量。** 实际进入 DRAM 的流量取决于缓存命中、行填充、写回和 NUMA 内存放置。当前用例未采集内存控制器或 NoC 计数器。约 94 GB/s 的数值来自历史现场，现有材料无法核定其采样口径或相对平台峰值的饱和程度。 [现场负载对照](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L21-L55)

## 现场对照给出的激发强度

源码转述了 2026 年 11 月 Y002 的实验。机器配有两颗 950 7592C，共 192 个物理核、384 个逻辑 CPU，内核为 6.6.0-140。下表的带宽和时长来自现场转述，原始 dmesg、vmcore 与带宽计数未随报告提供。 [源码实验记录](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L10-L37) · [用例来源 #874](https://github.com/wangxumarshall/sdcshield/issues/874)

| 现场负载 | 观察结果 | 对激发能力的判断 |
| --- | --- | --- |
| 全机单缓冲区流式读改写，约 94 GB/s | 149–185 秒发生崩溃 | 在该故障机上，持续的高并发读写是已观察到的有效负载。 |
| 全机压力降至约 72 GB/s，源码记有持续读取第二个缓冲区的变体 | 20 分钟未崩溃 | 带宽和读写形态同时变化，现有观察不足以求出临界带宽。 |
| 单 worker 扫 4 MiB，工作集驻留 L3，约 36.8 GB/s | 累计约 65 TB 未崩溃 | 单核的缓存吞吐和累计扫过量在该对照中均不足以激发。 |
| 受影响核上约 620 万次系统调用/秒、15 万次缺页/秒 | 20 分钟未崩溃 | 仅提高异常入口频率在该对照中不足以激发。 |
| 全机负载排除逻辑 CPU 34、35（同一物理核的 SMT 伙伴） | 408 秒后，受影响核上的 `auditd` 仍因坏栈相关故障崩溃 | 其他核产生的共享系统压力也能让受影响核显现异常。故障进程无需运行 NEON 压测。 |

这些结果支持“**全机内存系统压力下，受影响核出现间歇性地址错误**”这一判断。持续扫写增加了地址生成、加载、存储以及跨核共享资源持续繁忙的时间，现场异常最终在内核使用指针时显现。代码只顺序遍历普通用户缓冲区，没有主动交替访问相差 `1ULL << 41` 的地址。现场对照也无法把故障归因到地址生成单元（AGU）、寄存器、加载/存储单元（LSU）或某段具体电路。缺少频率、电压、温度、NUMA 和重复试验统计，149–185 秒仅代表报告中的复现时窗。 [现场地址现象与对照](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L10-L55)

## 怎样确认检测到了 bit 跳变

### 64 位地址 bit 41 由故障现场确认

记录崩溃时的 OS CPU、物理核与 SMT 拓扑、进程、PC/LR/SP、故障指令、FAR（故障地址寄存器）和 ESR（异常综合寄存器）。在 FAR 有效时，根据故障指令及寄存器，并结合可信的对象基址或栈范围，独立重建应访问的虚拟地址。若指针寄存器本身可疑，应以对象位置或栈范围交叉核对。用完整 64 位值做 XOR，仅当差值恰为 `1ULL << 41` 时，才确认该地址对只差从 0 数起的 bit 41。以下是与现场报告地址形态一致的演算示例。 [现场地址模式](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L10-L37)

```text
期望虚拟地址      0xffff_8000_1234_5678
异常 FAR         0xffff_8200_1234_5678
两者 XOR         0x0000_0200_0000_0000  =  1ULL << 41
```

`0x96000004` 与 `0x96000044` 均为当前异常级的数据中止，DFSC `0x04` 表示第 0 级地址翻译故障，`WnR` 位分别指示读和写。`pgd=0` 和 `Insufficient stack space` 提供页表或栈检查线索。缺少可信的预期地址时，结果记为崩溃待归因。压测机宕机后要依靠外部留存的日志或 vmcore，并将故障 CPU 与该轮实际 worker 集合对照。 [外部观测说明](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L57-L63) · [Linux v6.6 ESR 定义](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/include/asm/esr.h) · [翻译故障](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/mm/fault.c) · [坏栈日志](https://github.com/torvalds/linux/blob/v6.6/arch/arm64/kernel/traps.c)

### 用户态逐 lane 校验 32 位数据

- **输入与预期值。** 初始化把 `uint32_t((i * 2654435761u) ^ (uint32_t(cpu) * 40503u))` 同时写入 `buf[i]` 和 `gold[i]`。`cpu` 是框架内部 worker 编号，映射到 OS CPU 时应查框架拓扑。初值随元素和 worker 变化，和 `-s` 无关。每 pass 固定加 1，低位频繁翻转，高位靠进位改变。这个数据模式用于维持可重算的流式负载。
- **比较与留证。** 冷扫描逐元素比较 `buf[i]` 与 `uint32_t(gold[i] + applied)`，按模 `2^32` 计算。`uint32_t !=` 比较覆盖每个 lane 的全部 32 位，没有容差或跨 lane 聚合。首个差异记录 worker 编号、字节偏移、预期值、实测值和 XOR。偏移除以 4 再对 4 取模即可得到向量内 lane 编号。该 XOR 描述扫描时的差异，错误发生后继续执行的加法可能改变它的位型。
- **检测范围。** 该检查可发现扫描时留在 `buf` 中且能与 golden 区分的错误。两份数据使用同一次初始化计算，共同受到同一错误影响时可能看不出来。扫描之间被掩盖的差异也可能漏过。`PASS` 表示本轮未报告数据错误，地址翻转的判定仍依赖内核观测。首次扫描需等到约 20 秒，退出前无无条件收尾扫描，短跑返回 `PASS` 时可能还未扫描。
- **当前标签不可达。** `got ^ want` 在转成 `uint64_t` 之前至多 32 位，最大为 `0xffffffff`，所以日志的 `<== BIT-41` 分支永远无法命中。用户态 `mismatch` 能证明数据与预期不一致，故障点仍需结合现场查证。历史现场约一万次用户态全量回读未见数据不匹配。 [初始化、冷扫描与标签条件](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L138-L179) · [历史回读记录](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L31-L37)

## 复现配置与验证记录

在专用故障机上匹配全机负载时，`--no-slicing` 让选定 CPU 同时承担压力。`--cpuset` 可指定完整参与集合，也可复做排除目标核两个 SMT 伙伴的对照。源码提到的 `--skip 34,35` 属于原独立复现器。用 `-n` 限制 worker 或用 `--max-test-loop-count` 提前截断，都可能降低激发压力。记录实际 worker 数和 CPU 集合、内存放置、运行时长、带宽来源，以及可采集的频率、电压和温度。下面的 300 秒为运行时窗示例。 [CPU 集合选项](../../framework/sandstone_opts.cpp#L262-L286) · [切片选项](../../framework/sandstone_opts.cpp#L154-L159) · [用例分段配置](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L208-L224)

```sh
./builddir/sdcshield --no-slicing -e bit41_dram_stream_arm -t 300s
```

Meson 将用例编进共享源集，登记为 `TEST_QUALITY_PROD`。NEON 热循环由 `__aarch64__` 守卫，非 AArch64 在 `test_run` 中报告占位原因并返回 `EXIT_SKIP`。原报告在鲲鹏 920（AArch64 Linux 6.6.0-145.3.23.154.oe2403sp3）用既有二进制 `sdcshield-c18419e8d0e2-dirty`、`--no-slicing -n 1 -e bit41_dram_stream_arm -t 22s` 完成单 worker 正常运行。对应提交中的用例源码与当前内容一致，原报告反汇编所见热循环为 `ldr q0`、`add v0.4s`、`str q0`。冷扫描次数未独立计数，950 全机复现以历史记录为据。 [构建接线](../../tests/cpu/meson.build#L119-L124) · [平台分支与注册](../../tests/cpu/misc/bit41_dram_stream_arm.cpp#L189-L224)

```text
- { test: bit41_dram_stream_arm, result: pass }
# Loop iteration 1 finished, average time 22044.4 ms, total 22044.4 ms
- { test: mce_check, result: pass }
exit: pass
```
