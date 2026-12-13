> **移植记录（2026-12-08）**：本族 13 文件/19 实例自分支
> feat/memcpy-alu-neon-20261130 移植入 0203_pattern（用户裁决），
> 并同步 arm_add convention（.fracture_loop_count = -1 ×19——原分支
> auto-40 微骨折同病；TEST_LOOP 件粒度 40×N 迭代/段，段间 init+线程
> 重建，far_dram 每段重填 256MB 表）。原分支全套验证门证据见该分支
> 提交史（89ca6b12..b1a55b85）；asm & 审计清白（全族单指令房钉）。
> §3 战役纪律（轮播/频率/时长）仍待用户裁决执行。

# 0203_test —— panic 逆向序列变体测试族(计划记忆文件)

**日期**:2026-12-04(用户裁决立项)
**谱系**:`docs/cases/0203-effective-instruction-sequences-20261201.md`(三条已取证
故障序列)+ `docs/cases/0203-sdc-profile-panic-reverse-20261201.md`(画像报告)。
本目录把变体讨论(V1–V14)落地为测试件家族。
**分支**:feat/memcpy-alu-neon-20261130(migrate 树,探针家族连续提交史)。
**本文件地位**:家族的计划记忆——每件实现/验证/战役状态在 §5 追踪表更新,
后续会话先读这里再动手。

---

## 1. 病灶与激发公式(为什么是这个家族)

物理核 31 GPR 装载返回路在飞损坏(源点配方:**长延迟 × MLP × 全核并发**)。
11-01 命中 ttf 8.9s 证明**发作期内命中极快**;0.005%/分片是安静期画像。
变体策略 = 放大在飞暴露面积 × 加浓开火条件 × 多形态轮换保证发作期在场。

**命中概率 = 在飞暴露面积(延迟×深度) × 开火条件(并发+压力形态) × 发作期在场**

## 2. 硬性技术纪律(用户 2026-12-04 裁决,每件必须全中)

1. **C++ 写负载结构**——不用长块手写汇编,负载骨架用 C++ 表达;
2. **不固定寄存器序号**——房钉风格:单条指令 `asm volatile("ldr %q0,[%1]":
   "=w"(res):"r"(addr):"memory")` 形式钉死、寄存器编译器分配(=w/=r)、
   asm 文本零字面寄存器号;
3. **NEON 类型数据**——装载对象用 `uint64x2_t`(128-bit q 寄存器);
4. **输出值是随机数据**——金身/货物全部 `random64()` 家族纯随机,禁止
   规律模式(随机坏值才能区分"搬运损坏"与"计算错误");
5. **严格按 sdcshield 框架**——DECLARE_TEST/TEST_LOOP/memcmp 纪律/
   TEST_QUALITY_BETA/验证门全走(build 零警告+在册+会绿+objdump 门+
   注入全红+回归);一 patch 一件(rule 1)。

继承纪律:KNOWN BOUNDARY 如实声明;BETA 件验证必带 `--quality=-1`
(否则 0.04s SKIP 假绿);x86 非回归(文件 aarch64 门控+`#if
!defined(__aarch64__)` 双保险)。

## 3. 战役运行纪律

- **单件浸润时长 = 1 小时**(`-t 3600000`,用户 2026-12-04 裁决,3h 废弃);
- **轮播团承载**(V14):多形态每件 1h 轮换、24h 不断——发作期咬哪条
  形状都有对账员在场,优于单形态长跑;
- **频率边沿组合**(V13):freq_ramp_2g6g.sh(0.2↔2.6GHz@3s)与本族件
  并行跑——降频时内存延迟 ns 不变、在飞 cycle 数暴增;
- 战役目录 run-logs/<campaign>_<date>/,验收 = SUMMARY.tsv + progress.log
  + yaml_kept 空 + 无秒退陷阱。

## 4. 件设计全表(13 件 + 2 策略)

| # | 件名(建议) | 变体轴 | 一句话设计 | 源序列谱系 |
|---|---|---|---|---|
| V1 | `chase_neon_far.cpp` | 延迟外推 | leg-1 表推到 LLC(16MB)/DRAM(512MB)域随机远命中,K=8 MLP 同挂——"长延迟×MLP"配方直译 | ②快递链 |
| V2 | `chase_neon_numa.cpp` | 跨 NUMA | leg-1 表绑远端 node(先探测拓扑;单 node 诚实 SKIP) | ②快递链 |
| V3 | `chase_neon_tlbwalk.cpp` | 页表走查 | 大足迹(>TLB 容量)4K 页自驱逐,每条装载既过 LSU 又过 PTW——bit48 翻译 fault 子模式的对面 | ②+翻译侧 |
| V4 | `chase_neon_mlp_deep.cpp` | 深度到顶 | K=16/24 探 LSU 在飞上限(先实测吞吐拐点,钉在拐点下沿;K 环超在飞上限反而压窗口) | ②快递链 |
| V5a | `tls_neon_flood.cpp` | 密度极限 | 极小循环体 mrs tpidr_el0+房钉 ldr q 读 TLS 随机块——①的最繁忙路线推到物理上限 | ①名牌链 |
| V5b | `ldp_neon_flood.cpp` | 双端口 | ldp q,q(一条指令双返回端口 256-bit)洪流+环写读回 | ③公告栏 |
| V6 | `cascade_tls_chase.cpp` | 级联 ①×② | mrs→TLS 读 thread_num 形随机值→直接喂 chase 表索引→拼址→NEON 取货:坏值三跳传导 | ①+② |
| V7 | `cascade_text_chase.cpp` | 级联 ③×② | 五 q 连抄随机文本块→抄回文本当表项拼址取货(文本即索引) | ③+② |
| V8 | `ring_update_chase.cpp` | 自更新环 | leg-3 取回的随机货写回 leg-1 表项——跨迭代长依赖环+天然抗优化 | ② |
| V9 | `rw_flood_chase.cpp` | 读写双向 | 装载哨兵(②三棒)×写侧洪流(dstr4 形:同值四连 str 四目的地)同热循环——LSU 双向满载,最近似 memcpy_l2_cache_size 6/6 崩配方 | ②+写侧 |
| V10 | `chase_neon_dist.cpp` | 消费距离 | leg-1→消费距离扫描 d=1/8/32/128(距离垫=独立随机装载),区分 forwarding 路径 vs 写回寄存器堆 | ② |
| V11 | `addr_shadow_chase.cpp` | 地址显形 | 拼址结果先与纯 C 影子拼址比对地址本身再装载——把"野地址崩"变成可归案 miscompare(忠实复刻臂对照:同件双臂) | ② |
| V12 | `trampoline_flood.cpp` | 蹦床洪流 | mprotect(PROT_NONE↔READ)+触碰=受控制造 el0_da→ret_to_user,内核钢丝搬运路的唯一用户态入口 | ④蹦床 |

非测试件策略(不立件,进战役脚本):V13 频率下探(§3)、V14 轮播团(§3)。

### 每件共同底盘(照 chase_neon_mlp.cpp 范式)

- 房钉 `load_vec`("ldr %q0,[%1]" =w)/`load_u64`("ldr %0,[%1]" =r);
- 数据面:random64() 纯随机 128-bit NEON 货+全槽影子(64 槽起);
- 检测面:stage-1 LSU 字节精确比对+ZERO/WRONG-SLOT/GARBAGE triage+
  stage-2 轮换 ALU 四相 vs 纯 C 标量金身(#373 纪律);
- rowmajor 家族桶:顶部死装载占口+背靠背双 str;
- 钉界掩码(坏索引显形为 miscompare 而非 SIGSEGV);
- 头注:谱系+设计理由+KNOWN BOUNDARY 全量如实。

### 已知边界(全族)

- 掩码后拼址被咬=野地址崩溃而非 miscompare(V11 就是补这个面);
- 全部形状为**假设性激发设计**(panic 现场形状的变体,无命中背书);
  零命中=基线健康,非证明无效;
- V12 风险最高(内核页错误洪流):先单线程门试验证机器稳定,再全核;
  病灶发作时该件在场可能伴随整机死——这正是"忠实于受害者死法"。
- 内存纪律:V1 DRAM 档/V3 大足迹按物理内存预算分配(参照
  SDC_MESH_BUFFER_BYTES 先例),头注如实披露全核峰值。

## 5. 实现状态追踪(每件一行,完成即更新)

| 件 | 状态 | commit | 战役记录 |
|---|---|---|---|
| 目录+本计划 | ✅ 2026-12-04 | (本 commit) | — |
| V1 chase_neon_far | ✅ 2026-12-04(llc+dram 两档,验证门全过) | 见 git log | — |
| V4 chase_neon_mlp_deep | ✅ 2026-12-04(k16+k24 两档,验证门全过) | 见 git log | — |
| V9 rw_flood_chase | ✅ 2026-12-04(单件,验证门全过,五注入臂) | 见 git log | — |
| V6 cascade_tls_chase | ✅ 2026-12-04(单件,验证门全过,五注入臂含分层归因双向验证) | 见 git log | — |
| V8 ring_update_chase | ✅ 2026-12-04(单件,验证门全过,五注入臂含写回分歧归因) | 见 git log | — |
| V5a tls_neon_flood | ✅ 2026-12-04(单件,验证门全过,burst 形状如实披露 ldr/str 交替 ~50% 装载口占用) | 见 git log | — |
| V5b ldp_neon_flood | ✅ 2026-12-04(单件,验证门全过,三注入臂含板写面) | 见 git log | — |
| V10 chase_neon_dist{1,8,32,128} | ✅ 2026-12-04(四档,验证门全过,五注入臂含 PAD 垫面) | 见 git log | — |
| V11 addr_shadow_chase | ✅ 2026-12-04(双臂,shadow 臂验证门全过;wild 臂 crash 型红因框架 post-mortem 钩子挂起无法自动验证,如实声明边界) | 见 git log | — |
| V3 chase_neon_tlbwalk | ✅ 2026-12-04(单件,验证门全过,16MB NOHUGEPAGE 页域掩码自纠) | 见 git log | — |
| V2 chase_neon_numa | ✅ 2026-12-04(单件,验证门全过,mbind 四表 cpu/32 映射) | 见 git log | — |
| V7 cascade_text_chase | ✅ 2026-12-04(单件,验证门全过,五注入臂含分层归因双向闭环) | 见 git log | — |
| V12 trampoline_flood | ✅ 2026-12-04(单件,验证门全过,单线程先行风险纪律执行) | 见 git log | — |

| **vortex 谱系 A（12-11 自 feat/memcpy-alu-neon-20261130 搬运,序列①②③现场形状直译）** | | | |
| chase/tls_index/printk_text 三母件 | ✅ 2026-12-11(双门全过:全核 30s 零误报+RED 3 臂全红+objdump+逐字节还原 diff+zstd19) | d57c3d97/2ef3082d/39efa02e | — |
| NEON 面 3 件(printk/tls_neon_vortex) | ✅ 2026-12-11(同门;STALE 历史追查臂) | 6beba268/78773d12 | — |
| _intr rowmajor 钉装载 3 件 | ✅ 2026-12-11(同门+INJ4 ROT-ALU 第四臂) | cc96cd6f/b16d3a94/fda8b2eb | — |
| fp64 双面 3 件 + _intr 3 件 | ✅ 2026-12-11(同门+INJ4 FP64-ALU 面) | 66352eaf..99f3bfab 六笔 | — |
| chase_neon_mlp K2/K4/K8 三档 | ✅ 2026-12-11(三档全核门+RED 四臂分置三档+K8 objdump K 连硬门) | d2e79841 | — |
| **纯 C++ GPR 谱系(12-11,两 SDC 命中显形点 glibc memcmp 忠实形状,0203 审阅确认全矩阵空档)** | | | |
| gpr_load_mlp_storm | ✅ 2026-12-11(8MB 风暴+双金身+memcmp 判决字段;20s+RED+objdump 40 ldp 零 NEON) | 0ee9ea35 | — |
| cache_miss_gpr_load | ✅ 2026-12-11(64MB 跨页追逐 sysconf 动态页;逐跳 tag 寄存器直出+RED 双臂) | 3f049fe8 | — |
| sync_gpr_burst | ✅ 2026-12-11(barrier 纯 C++ yield;-n1/全核双跑+RED;独立库禁向量化) | e1414e2d | — |
| tls_branch_stress | ✅ 2026-12-11(noinline 调用返回×thread_local;objdump tpidr+stp/ldp lr 铁证+RED) | 261af7bd | — |
| gpr_multi_str{2,3} | ✅ 2026-12-12(写侧补位:同值多路 str+延迟终值+四归因链;RED 四臂全归因+objdump 背靠背双存) | 482f4b47 | — |
| **批 1（12-12 晚，0203 出规格：多读末次+判决字段+同址 WAW）** | | | |
| ldp_neon_flood_reread{2,3} | ✅ 2026-12-12(同源 N 次 burst 夹洪流只验末次;RED:CLEAN+TRANSIENT/DIRTY+PERSISTENT/死装载) | 16d7b1bb | 原件加死装载校验+环读回 verdict |
| cascade_tls_chase_reread | ✅ 2026-12-12(TLS 双读末次门;RED:CLEAN/DIRTY/stage-1) | dfa95ef1 | 原件 stage-1 加双 verdict |
| rot_consume_wb_waw{,_d1,_d3} | ✅ 2026-12-12(同址异值双存三档;RED:WAW-REORDER/VALUE-CORRUPTION;objdump 同基址双存) | 85f393ca | — |
| wr_shared same_slot 档 | ✅ 2026-12-12(env WR_WAW_SAME_SLOT=1 开;RED:STALE-k/VALUE-CORRUPTION;wr5/8/16 一改三得) | b0543150 | — |
| rw_flood_chase_waw | ✅ 2026-12-12(两同址对组间异值;RED:CROSS-PAIR;objdump str q 同基址双存) | 6b4de222 | — |
| **批 2（12-13，0203 瘦身版：per-core 复制+GPR 重读档）** | | | |
| chase_neon_mlp_pc{2,4,8} | ✅ 2026-12-13(per-core 复制修并发度:186 vs 111 核 A/B 实测;RED 带 seed) | 8f52eca3 | 原 k{2,4,8} 共享对照 |
| gpr_load_mlp_storm_reread{2,3} | ✅ 2026-12-13(多读末次门+verdict+seed;**有效性门 179 真命中 9 fail 全落 179 CLEAN+TRANSIENT+2 SEGV VA55:48**) | 4f5273e9 | — |
| **批 3（12-13 午，多次 str 多样性 11 id——0203_pattern_str/ 目录，详见该目录 README）** | | | |
| printk_text_vortex_multi_str{5,2}+八变体 | ✅ 2026-12-13(双门 12/12+12/12;可靠性门三连红根治实录;RED 四臂;objdump 五门) | c4d8d642+2724de07 | — |

实现优先级:V1→V4→V9→V6→V8→V5a/V5b→V10/V11→V3→V2→V7→V12。

**全部完成(2026-12-04)**:13 件 19 件次全部落地+验证门全过+推送
(89ca6b12..b1a55b85)。**轮播团已挂起**:run-logs/0203_roundup_19x1h_
20261204-1449/(主仓),19 件×1h 无限轮换、全核含 31、nohup 守护,
验收=SUMMARY.tsv+progress.log+yaml_kept。停止=kill 守护进程。

## 6. 验证门清单(每件逐项,缺一不 commit)

1. build 零警告(touch 重编译,warning/error=0 行);
2. 在册(`--quality=-1` 可见,注意 BETA 假绿陷阱);
3. 会绿(单线程+全核,`time` 计时真跑满时窗);
4. objdump 硬门(热循环:房钉形在位+零字面寄存器号+每件特定形状
   (如 K 连 leg-1 先于首条 leg-3));
5. 注入全红(每检测面≥1 臂,报文逐字段核对后还原零残留);
6. zstd19 回归 pass;
7. x86 非回归 by inspection;
8. commit -s,push 到 feat/memcpy-alu-neon-20261130。
