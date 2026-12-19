# 0102_pattern：0102 板 SDC 有效检出用例登记册（2026-09 → 2026-12-15）

> 本文件夹为**立档目录**（无测试代码、未挂 meson）——0102 板的测试谱系
> 已在本仓各目录（见 §7 现状映射），此处只登记一件事：**哪些测试用例在
> 0102 上真实检出过 SDC**（result: fail 硬件红，非 RED 注入、非能力声明）。
> 权威底账 = 研究仓（只读备份）`/home/sdc/tmp/root/arm64-sdc-fuzzing/opendcdiag/docs/CORE179_ALL_VALID_SDC_TESTCASES_20260923.md`。

## 1. 判定口径（与 09-23 登记册一致）

- 出现**唯一 `result: fail` 块**（grep miscompare 双计不算）；
- fail **锁定逻辑核 179**（cpu-mask 192 位中唯一 X 位 / `thread: 179`，
  三法交叉：cpu-mask 解码 + thread 字段 + exit 行），其余 191 核零错误；
- 有可追溯证据（docs 记载或幸存 yaml/日志/dump 落盘）。

**一句话总结**：截至 2026-12-15，0102 上真实检出过 SDC 的**测试用例**累计
**64 件**（09-23 登记册 57 + 后续 7 项）；测试通道的用户空间检出 100% 锁定
病核 179。健康核从未出红（12-14 六件审计 12 轮 × 191 核 × 10min 零误报复证）。
**通道边界**：该"100% 锁 179"只覆盖测试通道——应用现场通道另有**唯一一次
未归因数值异常**（11-20 HPCG，见 §6 末行），零核证据，不得写成 179 的账。

## 2. 时间线总览

| 时期 | 家族 | 件数 | 检出主力特征 |
|---|---|---|---|
| 2026-08（一代） | movbe 7 / mrn_rmw 8 / eigen 9 / memcpy 1 | 25 | 首批定位（发现 179） |
| 09-01~04（二代） | mrn_nuke/pairs/reloaded / agu_stress / neon_rot 早期 | 12 | 正向构造 + 移植 |
| 09-05~12（三代） | neon_rot_ldr_at_top 家族 + arm0102 ×4 | 14 | rowmajor ~8.2/min 最高率稳态 |
| 09-13~15（四代） | K-cells 官方 7 用例 | +6 新 | 两晚 7/7 全复现 |
| 09-16~17（五代） | 签名采集（dualcmp/str3_checkall，并入三代表） | — | 错值 100% 可寻回 |
| 十月 | 环境轴/生产化（FARRON 工作流、温度/电压/电流） | 0 新名 | 沿用既有件测率 |
| 11-02 | locv_b0 / locv_b2_mrn_pair_interleave | +2 | 113ms 级激发器 |
| 11-09 | **fp64_dump（冠军件）** | +1 | 65 SDC/10min 全 179 |
| 11-26 | k2pureload_l2 三档（34 dump 全 cpu11） | +3（待裁决） | 同窗两次整机复位 |
| 12-13 | gpr_load_mlp_storm_reread3 | +1 | ttf 2.0s，GPR 谱系首中 |
| 特殊 | core179_kernel_sdc_repro（内核面） | +1 | spurious fault/panic 复现 |

## 3. 第一代（2026-08，研究仓）：25 件

### movbe 系 7 件
`movbe`（57 唯一块/30min，~3.0/min，日常门首选）、`movbe_dump`（~2/min）、
`movbe_l1d`（~1.8/min）、`movbe_dump_golden`（45/30min）、
`movbe_dump_probe_xn`（低频）、`movbe_dump_probe_h`（1/10 seed 间歇）、
`movbe_dump_probe_x`（1/5 seed 间歇）。
⚠️ 排除 `movbe_dump_probe_c`（390 fail/5min = 多核 FP 一致性风暴，非锁 179，不同源）。

### mrn_rmw 系 8 件
`mrn_rmw`（6 唯一块/30min）、`mrn_rmw_dump`、`mrn_rmw_fwd`、`mrn_rmw_diff`
（8 条 100% ldr(tempB) 读错）、`mrn_rmw_diff_64k`、`mrn_rmw_nop`、
`mrn_rmw_nop1`、`mrn_rmw_nop4`。nop 曲线：0/1/2 持平 → 4 减半 → ≥8 归零。

### eigen 系 9 件（全部低率/间歇，需 30min+ 长窗）
`eigen_gemm_float/double/cdouble_dynamic_square`（+各自 _dump）、
`eigen_gemm_double14`、`eigen_svd`（SVD 单位翻转签名）、`eigen_svd_double2`、
`eigen_svd_cdouble_noavx512`。位翻转 85–93% 集中 IEEE-754 尾数、符号位免疫。

### memcpy 1 件
`memcpy1`（6 fail，**仅全套件并发压力下触发**，单测复测 0——判别变量=并发）。

## 4. 第二代（09-01~04，研究仓）：12 件

`mrn_reloaded_2src_alu`（**126/36min ≈ 3.5/min 全史最高率**，首失败均值
15.3s）、`mrn_pairs_2src_alu`（46/36min）、`mrn_nuke_2src/3src/4src_alu`、
`mrn_nuke_dense`、`mem_disambig_alu`、`agu_stress_2src`（19/30min，
19/19 thread 逐条验证）、`agu_stress_store_only`（无 reload 仍触发）、
`neon_rot_2src`（~1.1/min）、`neon_rot_store_only`、`neon_rot_u8x16`
（16×8b lane 塌缩 15×）。
源 load 梯度：1 源=0 → 2 源峰值 → 4 源回落（非单调）。

## 5. 第三代（09-05~12）：neon_rot_ldr_at_top 家族 + arm0102，14 件

**本仓 `tests/cpu/misc/` 现存整族 39 文件。**

- `neon_rot_ldr_at_top_rowmajor`（历轮 309/276/244/149/271/216/320/58/18/17，
  均值 ~246/30min ≈ **8.2/min 最高率稳态**，1019/1019 全 179；300s 检出窗
  激发器 B）；11-26 起有 L2 三档扩展（`tests/cpu/L2_cache/`）
- `..._rowmajor_dump`（dump 冷分支抑制 ~30×）、`..._rowmajor_gps`
  （=P0′ B 轨，**87/30min，87 dump 1:1 落盘，三方互证全 179**）、
  `..._rowmajor_dualcmp`（33 错误元素 100% 可寻回）、
  `..._rowmajor_str3_checkall`、`..._str3`、`..._sub`、`..._mla`、
  `..._offdiag`、`..._ldr4`
- arm0102 ×4：`kreg_select`（40/30min）、`kreg_not`、`fma_f32`、`kreg_logic`
  ——⚠️ 源码在研究仓 `tests/cpu/arm-0102/`，**当时未挂 meson，复跑须先注册**

K-cells 四代（09-13~15，两晚 7/7 全复现、fail 全 179）：
`..._k5far`（37/16）、`..._k5inter_rand`（72/50）、`..._k7p_rand`（78/34，
首晚全场最高）、`..._k7p_one`（42/8）、`..._k7p_hiham`（44/9）、
`..._k3res`（58/41）。共享骨架：顶部第 3 死 ldr + 双源 load + i%4 轮换
vALU + 背靠背双 str + 冷分支 memcmp。

## 6. 十一月以后（本仓 + 研究仓并行期）

| 日期 | 件 | 证据 | 备注 |
|---|---|---|---|
| 11-02 晨 | `locv_b0`（MRN pair base 整数探针） | E1 战役 **103 fail/36min（171.7/h）** 全核满载 | 研究仓；`docs/runs/20261112_int_vs_fp64_sdc_frequency.md` |
| 11-02 | `locv_b2_mrn_pair_interleave` | **113ms 出 fail，cpu-mask 稳定指认 179（两次迭代同核）** | 激发器 A：`taskset -c 144-191` 整插座满载；研究仓 |
| 11-09 | `neon_rot_ldr_at_top_rowmajor_fp64_dump` | **65 SDC/10min = 6.50/min，65/65 全 cpu=179，65 dump 落盘**；21 核=0→30 核=0→48 核=65 构型阶梯 | **0102 冠军件**（用户 11-19/11-21 两次亲口认证最有效）；本仓 `tests/cpu/misc/`；极简 asm 范式（仅 1 条钉死 ldr） |
| 11-26 | `..._rowmajor_k2pureload_l2_{128,256,512}k` | **34 fail dump 全落 cpu11**（movbe_log/gps_rowmajor_l2/ 落盘），同窗两次整机复位；179 offline 后 6/6 pass | **待裁决**：cpu11 红违反"仅 179 可红"双门纪律——测试逻辑缺陷 / 第二病核 / 复位前系统性塌陷三解未分，不记入有效检出主账 |
| 12-13 | `gpr_load_mlp_storm_reread3`（0203_pattern 谱系） | **9 fail 全落 thread 179** + 2 SEGV（FAR VA[55:48] 幽灵地址签名）；ttf 最短 2.0s；同 seed 同 round 不同坏值（排除软件确定性） | 双门纪律正例；`docs/reports/2026-12-13-batch2-dual-gate-and-179-hit.md` |
| 特殊 | `core179_kernel_sdc_repro`（本仓 `tests/cpu/misc/`，PR #356） | 内核面：全核满载下 OS 守护进程迁上 179 → 45× spurious fault WARN + 7+ panic 全 CPU 179，零 MCE | 复现环境配方（neon_rot_ldr_at_top + arm0102_kreg_mask 骨架交替）；F1 遗留=需降 TEST_QUALITY_BETA |
| 11-20 | **HPCG 现场数值异常（非测试件——应用层 field 事件，不入 64 件账）** | 15 次 CG 中 **Cal1[9] 残差 0.0167069，其余 14 次全部 0.00493961（3.38× 偏离）**；11:29-12:39 用时 70min26s；14/15 逐字节一致=运行自带确定性基线，1/15 偏离=单点坏值消费 | **未归因**：RAS 全静默（0102 一贯）、机器存活、11-21 验收轮未复现（HPL 1759.2 + HPCG 44.07 Gflops 全 healthy）——四特征全中 SDC 嫌疑形态，但零核证据；179 当时在线满载（192 ranks）为首要嫌疑、不得升格结论；first-failure 存证 B0102-numerical-evidence-20261121.tar.gz（原 ~/catmonitor-deploy，2026-12-15 实查目录已不存在；原始 workload-jobs 在 /var/lib/catmonitor/stress-cpu/ root 750 不可读） |

**十一月负空间**（同窗零检出，如实入档）：E2（50 整数件 12.5h）、E3（MA 9 件
2.4h）、E4（ma_l2evict 4 件）、E5（balsn 双 5h）、E6（fp64_2ldr_4ext_stp
双核 1h）——全部 0 fail；dup 五轮战役 ALU 冗余轴 0 检出。

## 7. 现状映射（2026-12-15 实测盘点）

| 位置 | 内容 |
|---|---|
| 本仓 `tests/cpu/misc/` | neon_rot_ldr_at_top 整族 39 文件（含冠军件 fp64_dump、P0′=gps、K-cells、fp64_dup{2,3} 扩展对、写侧三探针 strfwd/waw2str/dstr4、单元隔离 6 变体、replay）+ core179_kernel_sdc_repro |
| 本仓 `tests/cpu/L2_cache/` | rowmajor L2 三档族 85 文件（含 k2pureload_l2 三档、GPS 标签族、k 系六族） |
| 本仓 `tests/cpu/arm64/` | locv a1/a2/a3/b_pair_remote_store（b0/b2 在研究仓） |
| 本仓 `tests/cpu/neon_920/` | 920 收集包 172 件（含 core179_kernel_sdc_repro 副本） |
| 研究仓（**只读，永不修改**） | movbe / mrn_rmw / eigen / agu / mrn_nuke 各族原件 + arm0102（未注册 meson）+ 09-23 登记册 + 55 篇 CORE179 战役文档 |

## 8. 灭活对照要点（0-fail 反面证据 = 触发配方必要条件）

1 源不触发 / 纯 ALU 不触发 / 轮换 ALU 必要 / 背靠背紧时序必要（nop8 归零）/
热循环必须有 store（forwarding=20× 放大器）/ 输入必须非均匀（全 0 免疫）/
NEON 64b lane 绑定（4×32b 零触发、标量直译归零）/ **系统级满载必要**
（单核绑 179 永不触发；fp64_dump 量出 CPU4 干净阈值 (30,48] 核）。
完整对照表见 09-23 登记册 §八。

## 9. 运行口径与坑（0102 实战教训）

- 激发配置：`taskset -c 144-191`（4 号 socket 整块）全核含 179；单核绑 179 无效；
- **`-t` 单位是毫秒**（`-t 300` = 0.3s——11-02 曾因此误判零激发）；
- **`-e` 是前缀匹配**（会命中变体族分摊时长）——精确单测用 `--test-list-file`；
- 2026-11-26 用户指令（永久生效）：0102 上扩展用例验证一律先 offline 179
  （`cpu179-keep-offline.timer` 每 60s 强制离线）再跑全核门；12-09 起双门纪律：
  179 离线全核必须零红，上线后仅 179 可红；
- 全核满载战役有概率踩死整机（11-26×2、12-09×1 同构，48 kdump 在
  /home/sdc/vmcore）——深挖窗口须有界、输出落持久目录。

## 10. 边界声明

- 本册只覆盖 **0102 板**。0203 板 CPU31 命中账（六件：addr_shadow_chase /
  chase_neon_mlp_k2 / rw_double_read / rw_l2_slide / rw_l2_slide_rnd /
  sync_gpr_burst，另有 memcpy1_neon 四慢检测器 6h/1 记录）是**另一台机器**
  的账，勿混；0103 板 CPU27 为 rasdaemon L1D deferred error（无测试检出）。
- 研究仓数据可信度分层（SiliFuzz 污染窗口 8-26~8-28 作废、V5 统计误判经
  V6 修正、无 yaml 不参与结论）已在 09-23 登记册 §一载明，本册沿用它。

## 11. 出处索引

- 09-23 总登记册（57 件逐件证据）：研究仓 `docs/CORE179_ALL_VALID_SDC_TESTCASES_20260923.md`
- 09-24 专家通报（硬件归因）：研究仓 `docs/CORE179_SDC_HW_EXPERT_REPORT_20260924.md`
- 11 月频率汇总：本仓 `docs/runs/20261112_int_vs_fp64_sdc_frequency.md`
- fp64_dump 构型阶梯：研究仓 `docs/20261109/cpu4full48_fp64dump_10min/RESULTS.md`
- 12-13 GPR 命中：本仓 `docs/reports/2026-12-13-batch2-dual-gate-and-179-hit.md`
- k2pureload 复位与 dump：本仓 `movbe_log/gps_rowmajor_l2/`（34 件 cpu11 dump）
  + git 683b88c5 / 5e9c6f92 提交记载
