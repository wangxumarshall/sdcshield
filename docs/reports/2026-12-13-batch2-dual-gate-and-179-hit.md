# 批 2 双门验证报告 + 0102 CPU179 真命中实录（GPR 谱系首次命中）

**日期**：2026-12-13 凌晨
**Spec**：0203 第二批瘦身版（2.1 提级/2.2 保留/2.3 砍）
**对象**：5 新 id（chase_neon_mlp_pc{2,4,8} + gpr_load_mlp_storm_reread{2,3}，
提交 8f52eca3 / 4f5273e9）
**机器**：0102（鲲鹏 920，192 核；病核 179）
**口径**：全核，`--quality=-1`（BETA），`-t 20000`（20 s/件）
**输出**：`/home/sdc/xupeng/campaign-20261211/`（yaml 三份在案）

## 头条：有效性门抓到 179 真命中——双门纪律完美通过

**门 A 可靠性（179 离线）**：5 新 id+mce_check 6/6 `exit: pass` 零红。

**门 B 有效性（179 上线）**：`gpr_load_mlp_storm_reread3` **9 个 fail
全部落 thread 179**（191 健康核零红——cpu-mask 十六进制逐位核对，
拓扑分析 "Only thread of package 3 core 35"=逻辑 179）。按用户双门
纪律（"上线后仅故障核可红"）＝**测试逻辑正确性通过**；红本身是
硬件被正确检出。

### 命中证据链（预注册判读阶梯全部兑现）

1. **8 次 miscompare，判决字段全出**：`首读 sum==want（扫描#1 净）
   + 末次 sum≠want（扫描#3 错）+ golden-copy memcmp CLEAN（内存复
   读无差）→ TRANSIENT: in-flight`——**首读净+末次错+内存净=在途
   GPR 装载损坏三重独立证据，hit1 永久两义在本件自动出判决**
   （0203 规格的判决字段设计目的完全达成）。
2. **2 次 SEGV**：`RIP=glrsr_scan 热循环 ldr x,[x3,xN,lsl#3]`（addr2line
   实证行 89），`FAR VA[55:48] 非零`——框架签名匹配器直出"known
   VA[55:48] transient-fault signature"＝10-30 幽灵地址谱系（地址生成
   面被咬）。
3. **同 seed 同 round 不同坏值**（run 2 复跑：round=11 两次，got=
   0x443e... vs 0x82b2...，seed 相同）——**决定性排除软件确定性**：
   数据流同源而错误值不同＝硬件在途注入。
4. **两次独立 run 均命中**（run1 test-list 9 fail + run2 单件复跑
   2 fail，seed 各异）——物理概率性故障，179 相关性确立。
5. **retry 全红**（9/11 迭代失败，ttf 2-16s 分布随机）。
6. **对照反证**：可靠性门（179 离线）同件 6/6 绿；-n 1 单线程绿。

### 命中效率备注

20s 窗内 9/11 迭代命中（ttf 最短 2.0s）——相比 0102 历史冠军件
300s 检出窗，GPR 多读风暴+per-core 并发修复后的激发效率显著
（0102 病核对"8MB 纯 GPR ldr 风暴×多读"形状高度敏感）。**这同时
验证批 1/批 2 的 A/B 判读结构已开始产出真判别数据。**

## 批 2 交付账

| 项 | id | 核心门 |
|---|---|---|
| 2.1 per-core 复制版（提级项） | chase_neon_mlp_pc{2,4,8} | **并发度 A/B 实测：pc8=186 核有效（2280 CPU·s/12.27s wall）vs 原共享 k8=111 核（1464.6/13.14）——修复 1.56×**（node72 实测缺陷 48 vs 130 的修法验证）；RED 双臂 WRONG-SLOT/ZERO 带 seed |
| 2.2 GPR 重读档 | gpr_load_mlp_storm_reread{2,3} | 20s 真跑满（wall 20.17s）；RED 双臂 CLEAN+TRANSIENT / DIRTY+PERSISTENT（seed 字段在案）；objdump 热循环 8 连变址 ldr 零 NEON；**有效性门真命中（本报告头条）** |
| 2.3 死装载推广 | ——（node72 裁决砍掉） | 留档不执行 |

**共同增补兑现**：所有 fail 报文行内嵌 seed（random_format_seed
经 sandstone_p.h，mce_check include 先例）——run1 报文 seed=LCG:1042378856 /
run2 seed=AES:bbfe...（晨间裁决可直接复制 -s 重放）。

## 开发实录两病（RED 臂当场抓出，同谱系第四/五犯）

1. 旋转窗 `q=p+rot` 截断前缀——[0,rot) 永不装载，rot≠0 确定性红；
   修=模回绕全量扫描（每元素恰一次，序随 rot 变）。
2. 金身从 live buf 算——源污染自洽漏检；修=金身从快照算
   （golden_copy），注入单边性铁律。

## 计数链

0203_pattern 82→84 文件、93→98 实例；+5 全 BETA（PROD 641 不变）
→ 0102 实测 **641 PROD / 1083 q0 / 1087 q-1**（三级 --list-tests
与链账一致）。

## 后续建议（待裁决）

- 179 深挖（-s 重放×179 在线 / 伴随 mce_check/EDAC 盲区对照 /
  vmcore 窗口）——有踩死整机先例（11-26×2+12-09），本轮两窗
  存活属幸运，深挖窗口须有界+输出落持久目录；
- 本命中件已带完整判决字段+seed，可直交 node72 收编轮播团
  （0203 病灶同族假设下此形状为其高敏检测器）。
