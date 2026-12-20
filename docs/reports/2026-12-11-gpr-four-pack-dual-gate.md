# 纯 C++ GPR 谱系四件套双门验证报告（可靠性 + 有效性）

**日期**：2026-12-11 午后
**对象**：`tests/cpu/0203_pattern/` 纯 C++ GPR 谱系 4 件
（gpr_load_mlp_storm / cache_miss_gpr_load / sync_gpr_burst / tls_branch_stress，
提交 0ee9ea35 / 3f049fe8 / e1414e2d / 261af7bd，独立库
tests_0203_gpr_storm 禁自动向量化）
**机器**：0102（鲲鹏 920，192 核，无 SVE；病核 179）
**口径**：全核，`--quality=-1`（BETA 在册），`-t 20000`（20 s/件，用户令）
**输出**：`/home/sdc/xupeng/campaign-20261211/`（yaml 双份在案）

## 设计依据（两 SDC 命中的显形点直译）

两例 SDC 均显形于检测器自身 glibc memcmp——实测纯 GPR、4 路展开
8 ldp 在途、L2 驻留域。现有 59 件要么 NEON 数据要么房钉 asm，
"纯 C++（编译器生成）× GPR 域"为全矩阵空档（0203 审阅确认）。
四件即受害指令流的忠实形状：装载风暴 / 长延迟跨页追逐 / 全核
同步爆发（droop 边沿）/ 调用返回+TLS（lr/sp 与 tpidr 面）。

## 0203 审阅四修正采纳实录

1. `__builtin_ia32_pause` x86 内建不可用——自旋用
   `std::this_thread::yield()`（纯 C++，头注披露替换）。
2. 4KB 硬编码=阻断级缺陷——`cache_miss_gpr_load` 页几何
   `sysconf(_SC_PAGESIZE)` 动态取（本机 64KB 页）。
3. `std::random_device` 废取证闭环——四件全用框架 RNG
   （memset_random/random64，时间播种满足"不固定 seed"，命中后
   `-s AES:<seed>` 逐位重放）。
4. 负载 1 双证——红时金身副本 memcmp 复查自动出判决字段
   （memory clean=在途实锤 / dirty=存储路——hit1 永久两义自动化）。

## 逐件验证链（全实跑，-n 1）

| 件 | objdump 门 | 20s | RED 注入 |
|---|---|---|---|
| gpr_load_mlp_storm | 40 GPR ldp、0 NEON | pass | golden ^1 → fail |
| cache_miss_gpr_load | 依赖链 ldr→and→add→b.ne、零 NEON | pass | tag 臂+sum 臂双 fail |
| sync_gpr_burst | 38 GPR ldp、0 NEON | -n1+全核双 pass | golden ^1 全核 fail |
| tls_branch_stress | tbs_leaf: stp x30 → mrs tpidr_el0 → ldp[tpidr] → ldp x30 → ret | pass | golden ^1 → fail |

每臂注入后还原复跑绿、git diff 零残留。

## 开发实录三 bug（头注留档，检测器先证自己不瞎）

1. v1 金身域（8MB）≠遍历域（64KB 子窗）——首周期 40ms 确定性红。
2. v2 TEST_LOOP N 语义误用（N=周期数非元素数；1M×15ms=小时级
   检查间隔→死旋）——修为 N=16/4/64。
3. GCC 把 8 槽连续归约自动向量化（1/4 件提交版混入 6 处
   ldr q）——独立库 `-fno-tree-vectorize -fno-tree-slp-vectorize`
   修正；objdump 门口径修正=必查 ldr q。

## 门 A：可靠性（179 离线，全核 20 s/件）

179 离线 + `cpu179-keep-offline.timer` 在岗。4 件 + mce_check
= 5/5 完成，`exit: pass`，零 fail 零 skip
（`reliability-gpr4-179off-20s.yaml`）。

## 门 B：有效性（179 上线，全核 20 s/件）

停 timer → 上线 179（192 核）→ 5/5 完成 `exit: pass`，零 fail
（`validity-gpr4-179on-20s.yaml`）。判读（诚实口径）：
191 健康核零红=假阳性面干净；179 本 ~2 分钟有界窗未发作=诚实
负结果（间歇性故障；抓错能力由 RED 注入臂证明）。跑毕立即还原
（179 离线 + timer active 已核对）。

## 计数链

0203_pattern 68→72 文件、76→80 实例；+4 全 BETA（PROD 641 不变）
→ 0102 实测 **641 PROD / 1069 q0 / 1073 q-1**（= 1065/1069 + 4）。
