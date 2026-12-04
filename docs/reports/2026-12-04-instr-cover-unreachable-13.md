# instr_cover 批 G — 633 清单 13 件"不可达"三层裁定声明

> 2026-12-04。配套工程：tests/cpu/instr_cover/ 38 件真覆盖（批 A-F，
> `7cfd0b0c..7418973b`）。本文档是 51 件清单剩余 13 件的处置声明
> ——按鲲鹏 920（TaiShan v110，ARMv8.2-A）微架构对应关系分三层，
> 不是一句"不可达"。

## 第一层：EL2 部署边界（9 件）——硬件在 920 上存在，EL0 部署形态测不到

| 633 测试 | 633 测的面（x86） | 920 对应微架构 | 部署条件 |
|---|---|---|---|
| vmx_vmexit_pause | guest PAUSE 触发 VM-Exit | EL2 trap（WFI/YIELD 可配 trap） | KVM guest + VMM 配置 |
| vmx_vmexit_vmcall | VMCALL 触发 Exit | **HVC → EL2 trap** | 同上 |
| vmx_vmexit_cpuid | CPUID 触发 Exit | MRS 读系统寄存器（可配 trap） | 同上 |
| vmx_vmexit_{to,from}_cr8 | CR8 读写触发 Exit | MSR/系统寄存器访问 trap | 同上 |
| vmx_vmexit_to_dr7 | DR7 写触发 Exit | 调试寄存器访问 trap（MDSCR 系） | 同上 |
| vmx_vmexit_invd | INVD 触发 Exit | cache 维护指令 trap（DC/IC IVAU 配置后） | 同上 |
| vmx_io_exit | IO 端口访问触发 Exit | MMIO load/store trap（920 无 PIO） | 同上 |
| vmxmsr | MSR 跨核一致性 | 系统寄存器跨核读一致性 | 同上 |

**裁定**：920 实现了完整 EL2/VHE（跑 KVM 的 920 服务器每个 guest exit
走的就是这条路径）——这不是"硬件不存在"，是**控制权在 hypervisor、
裸机 EL0 进程碰不到**。当前部署形态（裸机 EL0 单进程框架）不可达；
若未来以 KVM guest 形态部署 sdcshield，可写 HVC / MRS-trap /
MMIO-trap 三件真覆盖（本层 9 件按此三族归并）。**记为部署边界外
的可测面，非永久不可达**。

## 第二层：RAS 近邻（2 件）——同使命由 920 的另一机制承担

| 633 测试 | 633 测的面 | 920 对应 | 承担件 |
|---|---|---|---|
| ifs / ifs_array_bist | 运行时 SRAM 阵列自检（Intel IFS，MSR 0x17c 接口） | 920 无运行时 In-Field Scan；**同使命由 RAS/EDAC 承担**（L1/L2 ECC、L3 poison、CE/UE 上报） | tests/common 的 `mce_check`（EDAC-backed，PROD 必过件）——错误检测读侧已覆盖 |

**裁定**：Intel SPR 的 IFS 机制 920 无对应接口；"运行时硬件自检"的
使命在 920 上由 RAS/EDAC 体系实现，`mce_check` 已覆盖其用户态可观测
侧（EDAC 计数读出与上报）。**不重复写件**。

## 第三层：真无对应（2 件）——920 无此部件，近邻面已覆盖

| 633 测试 | 633 测的面 | 920 状况 | 近邻已覆盖面 |
|---|---|---|---|
| smi_count | SMI（x86 SMM 模式中断）计数 | 920 无 SMM；最近的是 EL3/ATF（EL0 不可达） | 中断路径：instr_cover 批 E `exceptions_arm`（信号往返） |
| x87_sqrt | x87 80-bit 扩展精度开方 | ISA 层不存在（920 FP = IEEE f32/f64/FP16） | 标量开方：批 B `vsqrt_family_arm`（vsqrt f32/f64 标量+向量） |

**裁定**：x86 独有架构（SMM、x87），920 无对应部件，不写占位件
（占位 SKIP 条目与假覆盖同罪——CLAUDE.md 规则 6 精神）。近邻面
（中断路径、标量开方）已由批 B/E 覆盖。

## 汇总

51 件 = **38 件已真覆盖**（instr_cover 批 A-F，全 BETA，0102 实测
620 PROD 不变 / 789 q0 / 793 q-1）+ **9 件部署边界外**（EL2，条件
成熟可补 3 族）+ **2 件使命已由 mce_check 承担** + **2 件无对应**
（近邻面已覆盖）。
