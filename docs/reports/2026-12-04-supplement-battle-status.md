# Supplement 假覆盖修复工程 — 战役状态快照

> 生成：2026-12-04 18:00 左右（会话中断保护记录；用户指令：不碰 git，
> 其他 Claude 进程可能污染任务，先落盘再继续）。
> 权威计划：docs/superpowers/plans/2026-12-04-supplement-fake-coverage.md
> 运行台账：.superpowers/sdd/2026-12-04-supplement-fake-coverage/progress.md

## 一、任务内容（是什么）

**Goal**：为 11 项"假覆盖"CPU 微架构面各写一个真覆盖测试件，放入
`tests/cpu/supplement/`，全套验证门（G1-G6）后逐批提交。

**用户新指令（2026-12-04，影响批次 5-11 设计）**：
1. 负载数据改为**随机 NEON 类型数据**（框架 RNG random64，per-thread
   流，-s 可复现）——替代确定性标签/pattern；
2. 测试负载**全 C++/intrinsics**（yield/pause 提示 asm 除外——族习语）；
3. 先验证可靠性和有效性（G1/G3/G4/G5 全门），暂不 git 提交
   （另一会话占据 main 分支，双会话冲突未裁决）。

**负载口径回答（用户问：测试负载不变吗？）**：负载内核（CAS 自旋、
seqlock 三态、账本对账）沿用已验证模式不变；覆盖面全部真化（拓扑
绑定/真非对齐/共享通道/…）；负载数据按新指令随机化 + 双路互检
（随机载荷写非对齐主槽+对齐镜像/NEON 主+标量金身，读者双路逐位比对）。

## 二、批次进度（11 批）——**工程已完成（2026-12-04 20:30）**

| 批 | 件名 | 状态 | 验证 | git |
|---|---|---|---|---|
| 0 | 目录骨架 meson | ✅ | G1/G5 | fb5680d4（feat 远程） |
| 1 | spinlock_cluster_contention | ✅ | 全门 | 430abb45（feat 远程） |
| 2 | spinlock_socket_contention | ✅ | 全门 | 078128a6（feat 远程） |
| 3 | mesh_directed_topology | ✅ | 全门 | c7124732（feat 远程） |
| 4 | atomic_line_boundary_1b | ✅ | 全门 | c7d07466（feat 远程） |
| 5 | atomic_simd_unaligned_v2 | ✅ | 全门 | 未提交（新副本盘上） |
| 6 | atomic_simd_128_neon | ✅ | 全门 | 未提交（新副本盘上） |
| 7 | atomic_simd_512_shared | ✅ | 全门（RED lane 32 点名） | 未提交（新副本盘上） |
| 8 | mmu_domain_switch | ✅ | 全门（RED zone/page/round） | 未提交（新副本盘上） |
| 9 | numa_affinity_diff | ✅ | 全门（RED 远端臂 node3 点名） | 未提交（新副本盘上） |
| 10 | l2_residency_controlled | ✅ | 全门 + G2 objdump | 未提交（新副本盘上） |
| 11 | sve_fma_tail_exhaustive | ✅ | SKIP 路径 + gem5 三档 | 未提交（新副本盘上） |

**终扫（2026-12-04）**：11 件 `-n 1` 全扫 = **10 pass + 1 skip**（SVE 件在
无 SVE 的 0102 上正确 SKIP）。批次 11 SVE 路径 gem5-fi CHAOS SE 验证：
VL 256/512/1024 三档全 `SDCSHIELD_FAILS=0` + **checksum 跨档逐字节一致**
（`a6b141ef6e4eac8f`×3——位精确跨 VL）；RED 注入 gem5 内命中
（entry 511 sve=…b9 vs scalar=…b8 六 u64 直出）→ 还原 GREEN。
此树 `sve_vl_se` 单位 256b/param（README 128b 口径是另一树），param
范围 1-15 → 128 档不可达（诚实披露）。

### 后会话追加的修复（全部在新副本验证）
- 批次 8/9 do-while 尾段坑（for 首检 false → 0 轮 → 兜底误报——批次 3
  坑的 for 变体，批次 9 -n 1 实录后两批统一改家族 do-while 习语）；
- 批次 10 asm 窗（"w" 约束打印 v0 名 assembler 拒绝 → fmov 习语 q0/q1
  写死 + GPR 传地址）+ 注入条件不可达修复（i&0xff 低 4 位恒 0——Task 1
  同款数学教训，改 i>>4&15）；
- 批次 1 INJECT 时间炸弹磁盘版修复（&4095 残留长窗假阳性——feat
  远程 430abb45 待补提交）。

### 本会话完成的三个关键修复（批次 3/5）
1. **批次 3 版本 +2**（c7124732 内）：`ep = v+1` 起步 ep=1 发布后 ver 仍奇
   → 首轮读必 RETRY；fracture 尾段只跑 1 轮时唯一一轮 RETRY → reads=0
   兜底误报 "writer stalled"（-n 1 下 21 段 1 段 fail 4.8%，MDDBG 实证
   v0=1 全段仅 1 次读轮）。修复：步进 +2 恒偶序列。
2. **批次 5 槽重叠**：128b 槽首版偏移 {1,3,7,15} 互相错位覆盖 → epoch
   一致窗内确定性 mismatch。修复：{1,19,39,63}（mod 16 梯度保留）。
3. **批次 5 哨兵条件**：报文条件 `bad_slot >= -2` 把哨兵 -1（全过）误放
   进 BAD 分支——memcmp==0 却报 mismatch（hex dump 全同实证）。修复：
   `bad_slot != -1`。

### 批次 5 验证实录（随机化改造后）
- G1 build 零警告；
- G3 RED：镜像槽 veorq(v,1) 注入 → 报文 "16b slot main@buf+63 (unaligned
  NEON) vs mirror@buf+144 (aligned NEON) mismatch at epoch 2: main=90ce…
  mirror=91cf…"（mirror 逐字节 = main XOR 01，双 raw 直出精确点名）→
  还原 GREEN；
- G4：-n 1 三连 pass + 全核 pass；
- G5 zstd19 pass。

## 三、双会话冲突实录（关键背景）

1. 本机另有**两个 Claude 进程**：pts/3（13:24 启动）、pts/18（16:02 启动，
   teammate-mode）。**用户确认都不是用户的**。
2. pts/18 会话于 **16:56:26 把仓库从 feat/migrate-opendcdiag-tests 切到
   main**，16:56:33 pull 合入 PR #885（ce7893d3）——我正在跑批次 5 验证
   的窗口。git reflog 实证。
3. 后果：supplement/ 的 4 个已提交 .cpp + meson.build 的**工作副本被
   checkout 清掉**（tracked 文件）。批次 5/6 稿为 untracked，checkout
   未清，幸存。
4. 处置（用户指令"先不用 git"）：
   - `git show feat/migrate-opendcdiag-tests:tests/cpu/supplement/<f>` 只读
     导出恢复了 4 cpp + meson.build（untracked 副本落盘）；
   - tests/cpu/meson.build 尾部手工加回 subdir('supplement')（此文件是
     tracked，本修改会让 main 工作区 dirty——继续工作的必要条件）；
   - **不做任何分支切换/提交/pull**，等用户裁决。
5. **我的提交资产安全**：批次 1-4 四个提交全部在 feat/migrate-opendcdiag-tests
   本地+远程（c7d07466 链顶端），对方 checkout 不影响分支对象。
6. 剩余风险：对方会话若再 checkout/pull，tracked 文件（tests/cpu/meson.build
   的 subdir 行）会被覆盖丢失（重加即可）；untracked 的 supplement/ 文件
   不受 checkout 影响（除非对方跑 git clean——未观测到，但需警惕）。

## 四、恢复工作的入口（若会话再次中断）

**⚠️ 工作区已迁移（2026-12-04 18:15 用户指令）**：原仓库
/home/sdc/wangxu/sdcshield 被未知会话反复占用（main →
fix/vmcore-repro-detection，对方活跃工作），用户令整仓复制到
**/home/sdc/xupeng/sdcshield**（rsync -a 排除 builddir，87404 文件
全量一致，git fsck 干净，feat 分支 @ c7d07466 恢复，supplement 7
文件 + meson 链完整）。**后续所有工作在新副本做**；原仓库冻结不动。

1. 读本文档 + 计划文档 + ledger 三件套恢复上下文（原件在
   /home/sdc/wangxu/sdcshield 下，新副本内同路径同内容）；
2. 新副本工作区检查：`git -C /home/sdc/xupeng/sdcshield branch
   --show-current` 应为 feat/migrate-opendcdiag-tests；
   `ls tests/cpu/supplement/` 应含 7 文件（6 cpp + meson.build）；
3. 检查 tests/cpu/meson.build 尾部有无 subdir('supplement')；
4. 继续顺序：批次 6 构建验证（新副本 builddir 首建 + -n 1 + 全核 +
   RED 注入）→ 批次 7-11 编写与验证 → 用户裁决后统一走 git 提交
   （新副本私有，commit/push 不再影响对方会话，待用户点头）。

## 四b、遗留待办（git 可用后）

1. **批次 1 提交 430abb45 带 &4095 INJECT 残留（时间炸弹）**：长窗跑
   loop count 翻倍超 4096 段必丢计数 → 假阳性。磁盘版已修（副本内
   spinlock_cluster_contention.cpp，2026-12-04 17:5x，双档复验 pass），
   feat 分支需补修复提交。
2. 批次 5（随机化版）/批次 6 两件未提交——验证全过后待批次 5 补提交。

## 五、批次 7-11 设计决策摘要（计划文档为准）

- **批 7 atomic_simd_512_shared**：全部线程共享 1 个 64B 通道（原假件
  独占通道自写自读）；写侧 CAS 锁 + 锁内 seqlock；载荷 [ep:8B | 随机
  48B | ep 副本:8B]（首尾双写自校验 + 镜像互检）；4×vst1q。
- **批 8 mmu_domain_switch**：A/B 两块 mmap 区 madvise(DONTNEED) 对打 +
  本侧全页扫描（dTLB 全量失效→PTW 重填）；页数据 = 页号 XOR 随机盐
  （随机 NEON 生成盐）；跨页界 8B 抽查；ASID 是 EL0 不可控——头注披露。
- **批 9 numa_affinity_diff**：mbind(MPOL_BIND) 真绑定本地/最远 node
  双臂；init 随机 NEON 填充数据页（golden 副本对齐保留），同负载
  vld1q 流读 + element-exact 比对；单节点 log_skip。
- **批 10 l2_residency_controlled**：读 cache sysfs L2 size，三档热集
  梯度 {2×L1D, L2/2, 3/4×L2} + 超容对照臂 {3/2×L2}；单 worker 精确
  touch 集；随机 NEON 数据 + 同址读转发校验。
- **批 11 sve_fma_tail_exhaustive**：热循环零 IO；批量穷举 f64 尾数边界
  操作数表（边界表 + 框架 RNG 随机操作数混合）svmla 全 VL → 轮末逐
  元素 vs 标量 std::fma 金身；无 SVE 诚实 SKIP。
