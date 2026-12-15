# 0103 CPU27 L1 cache error + HPCG SIGBUS 事件尸检报告

**日期**：2026-12-15（事件 2026-11-23 07:37:05 +0800）
**任务**：用户令——调出 0103 HPCG 异常退出当时的具体情况；判断是否为某指令序列计算错误；寻找触发 SDC 的特征序列
**证据源**（全部原始在案）：0103 rasdaemon sqlite（arm_event×3 + memory_failure_event×2）、`/var/log/messages-20261205` 轮转（内核原文）、`/var/lib/catmonitor/` 运行态、`B0103-attribution-20261123.tar.gz`（前任 11-23 归因包，含 coredump 元数据）、xhpcg 二进制（容器内提取，md5=9b5fcca217ca23c22df317cc76d2f1f7，带 debug_info 未 strip）

---

## 一、当时具体情况（时间线全链）

```
07:36:39  CATMonitor "HPL then HPCG campaign coordinator" 启动（auto-stress 轮换）
07:36:41  xhpcg 启动（podman 容器内，UID 65532）：
            /opt/catmonitor/stress/runtime/hpcg/xhpcg --nx=48 --ny=48 --nz=48 --rt=3600
            taskset 钉死单核：Cpus_allowed_list: 27（MPIDR 0x810e0300）
            VmHWM 116MB / RssAnon 94MB / Threads 2（主线程+信号线程，纯串行计算）
07:37:05  （启动后 24 秒）GHES APEI 报硬件错误：
            error_type: cache error；cache level: 1
            the error has not been corrected（未纠正，severity: recoverable=deferred）
            physical fault address: 0x2329de0078
            事件 CPU 上下文 = xhpcg PID 1230931 正跑在 [027]
07:37:05  内核 memory_failure：dirty LRU page 毒页化 → Sending SIGBUS to xhpcg:1230931
            → HPCG 异常退出 = 被内核以 SIGBUS(7) 处决（非自身退出）
07:37:06  systemd-coredump 存 core（elfutils disabled 仅存文件不解栈）：
            core.xhpcg.65532.0fbd…fc.1230931.1795390625000000.lz4
            ⚠ 22 天 > 保留期，现已过期删除（/var/lib/systemd/coredump/ 无此件）
07:37:05  rasdaemon 入库（arm_event id=3 + memory_failure_event id=2）
```

**HPCG 死因 = SIGBUS 硬件毒页，不是数值验证失败**（退出信号 7，非 INVALID/FAILED 判定；死时无任何 validation 输出）。

## 二、CPU27 是固定坏核——三连同核同型事件账

| 时间 | MPIDR | error_info | 物理地址 | 受害进程 | SIGBUS |
|---|---|---|---|---|---|
| 2026-09-27 00:10:11 | 0x810e0300 | 0x400014 | 0x21e0990070 | 不可考（日志轮转已丢） | 无配对记录 |
| 2026-10-06 17:56:32 | 0x810e0300 | 0x400014 | 0x22908d6070 | **openblas_dgemm（PID 2296386）** | ✅ 杀死 |
| 2026-11-23 07:37:05 | 0x810e0300 | 0x400014 | 0x2329de0078 | **xhpcg（PID 1230931）** | ✅ 杀死 |

三条**同一 MPIDR、同一 error_info（L1 未纠正 deferred）、不同物理页、跨负载（dgemm/HPCG）、月级自然频率**——CPU27 的 L1D 有固定故障位点，与负载无关（不挑指令序列，挑核）。

**12-08 前任定向战役（负结果，诚实入账）**：`cpu27_l1d_campaign.sh`（CPU27 单核 l1d_fma_droop_coherence+movbe_l1d 压测 + 兄弟核 droop，12 轮 × 180s）——**零复现**（fails=0 / hw_err=0 / droop_sdc=0 ×12）。月级频率下 36 分钟未踩中属预期，不构成反证，但说明短窗定向无效。

## 三、"是否是某个指令序列出现计算错误"——判定：不是

1. **没有计算错误发生**：HPCG 未输出任何数值验证失败；错误位在 L1D 脏行，回写驱逐时被 RAS 框架捕获（deferred error），内核将物理页 0x2329de000 毒页化并 SIGBUS 处决消费者——**错误数据被硬件错误网络成功拦截，未流出**。这是显性硬件故障（CE-uncorrected-deferred → memory failure），**不是 SDC**；
2. **没有 SDC 的证据，也没有 SDC 的排除**：本次事件形态（毒页+SIGBUS）本身证明坏位走到了回写边界；若同一位点在 load-hit 路径上漏检，才是 SDC——本次观测不到该路径的行为。

## 四、指令级定位的诚实边界 + 二进制实况

**无法给出"咬中的那条指令"**：core 文件已过期删除（无 NT_PRSTATUS 寄存器/RIP）；内核日志无用户态 RIP（memory_failure 只打 PFN）；PA 0x2329de0078 无法映射到进程数据结构（无 core 的映射表）。24 秒死亡点在 setup 后的 CG 早期（48³=110592 未知数、nnz≈3M，单核 setup 秒级完成）。

**已提取的实况**（xhpcg 反汇编，非推测）——HPCG 串行 CG 的 SpMV 真内循环（`ComputeSPMV_ref [clone ._omp_fn.0]` @0x18850）：

```
18850: ldrsw x1, [x3, x0, lsl #2]   ; 列索引 colInd[k]（int32 符号扩展）
18854: ldr  d2, [x4, x0, lsl #3]    ; 矩阵值 A[k]（FP64 流式）
18858: add  x0, x0, #1              ; k++
1885c: ldr  d1, [x6, x1, lsl #3]    ; ★ 间接收集：x[colInd[k]]（变址 gather load）
18860: fmadd d0, d2, d1, d0         ; FMA 累加（错误值直接静默注入处）
18864: cmp/b.gt → 行内循环
1886c: str  d0, [x11, x5, lsl #3]   ; 行结果写回 y[i]
```

每行非零元 27 点 stencil 逐行推进；`ComputeSYMGS_ref`（前后向三角解）另构成 RAW/WAW 依赖链读写。CG 主循环 = SpMV + SymGS + dot×3 + WAXPBY×2 的重复轮换。

## 五、"触发 SDC 的特征序列"判读

1. **这次事件没有触发序列可指认**——CPU27 的 L1D 故障与指令序列无关（三连跨负载、同核同型），指令序列只是当时的在场者；
2. **CPU27 的 SDC 风险面**（假设坏位持续存在）：load-hit 路径漏检 → 坏值进寄存器 → 上图 `fmadd d0` 静默累加——这正是 SpMV gather 链的形状：`ldrsw 索引 → ldr 值 → ldr 变址收集 → fmadd`。索引坏值则呈变址野读（错地址或 crash）；
3. **与 sdcshield 检测器谱系的映射**（形态已在库）：
   - 间接收集 gather load ↔ `addr_shadow_chase` / `chase_neon_mlp` 家族（变址装载+影子校验）
   - 值流 FM64 消费 ↔ `rot_consume_wb` / `chase_neon_fp64` 家族（ALU 消费面+金身比对）
   - SymGS 依赖链读写 ↔ `rw_*` / `dep_chain` 家族
4. **对 0103 的建议**（等用户裁决，本报告零修改红线未动任何东西）：
   - CPU27 与 0102-CPU179 同病相怜（固定坏核、月级频率、SIGBUS/毒页形态）——可复用 179 的处置先例：下线或 keep-offline timer；
   - 若要 SDC 检测定向：0103 的 sdcshield（/home/sdc/wangxu/operator/sdcshield）在 CPU27 单核长窗（天级）跑 chase/rot 谱系——36 分钟战役已证无效，需要与自然频率同量级的窗口才有意义；
   - 12-05 轮转文件 1400 万行中 11-23/10-06 事件原文已核对（无更早第四事件痕迹；09-27 原文已随轮转丢失，仅 rasdaemon 库存证）。

## 六、验证边界声明

- xhpcg 二进制从容器（catmonitor-stress-cpu，3 周前创建/Up 7 days）提取，md5 与 0103 上副本一致；但 coredump 元数据 COREDUMP_EXE 的容器内二进制是否与当前容器内二进制**逐字节同版**未证（容器 3 周未重建，时间上覆盖 11-23 事件，但未做 BuildID 比对——BuildID=e8c5a6fc3c20e0b3d03111d9712d87ef71c31496 已记录在案可复核）；
- page_type 口径：rasdaemon 归类 "clean unevictable LRU page" 与内核原文 "dirty LRU page" 不一致，以**内核原文为准**（dirty——L1D 脏行回写 deferred 的典型形态）；
- 09-27 事件仅有 rasdaemon 一条 arm_event，上下文不可考。

**落盘**：本报告（0102 侧）+ 全部原始证据在 0103（rasdaemon db / messages-20261205 / B0103-attribution 包 / /tmp/xhpcg.bin）。跨板三元组：(0103, /var/lib/rasdaemon/ras-mc_event.db + /var/log/messages-20261205 + B0103-attribution-20261123.tar.gz, 事件 2026-11-23 07:37:05 +0800)。
