# 122 号核心 SDC 测试用例分级名单（Testcase Pool）

> **注（2027-01）**：`scripts/run/sdc_detect.sh` 已改为直接使用源码清单
> `scripts/run/sdc_detect_manifest.tsv`（由 `gen_sdc_detect_manifest.py` 扫描
> `DECLARE_TEST` 生成）与二进制 `--list-tests-isa`，不再读取本文件；本文件保留
> 作为历史检出记录与 FARRON 研发资料。

> **生成**：2026-10-25
> **依据**：全频率战役一手台账（2026-09-24 ~ 2026-10-25，1.45 ~ 2.5GHz 全档，含 10-24/25 大爆发 123 发逐发核验）
> **判定标准**：
> - **活跃级（Testcase Pool）**：任何频率档下曾在 122 号核心上产生 ≥1 次真 SDC 检出（cpu-mask 精确锁定 thread 122）
> - **基础级**：战役清单内从未真检出（全净 / 墙收 / 假阳性，见文末排除说明）
>
> **清单宇宙**：频率战役 57 项清单（movbe/mrn/neon_rot_ldr_at_top/对照/arm0102/eigen）+ 2 个本尊 = 59 项。
> 狩猎 v3（9-24~27，116 项通用套件）仅 probe_c_sve 真检出（已入池），其余不计入本宇宙。

---

## 一、活跃级 Testcase Pool（39 项）

### 1. movbe 族 —— 15 项（MovBE / SLF 存储转发路径；@2.5 全族 30min 必触发，阈值 ∈(1.9, 2.1]）

| # | 用例 | 首次检出 | 战绩摘要 |
|---|------|---------|---------|
| 1 | `movbe_sve` | @2.5 | 10-15 起 4 档复现（2.5 秒级→2.3 25s→2.1 70s） |
| 2 | `movbe_dump_sve` | @2.5 | 2.5/2.1 双档检出 |
| 3 | `movbe_dump_probe_a_sve` | @2.5 | 同上 |
| 4 | `movbe_dump_probe_b_sve` | @2.5 | 同上 |
| 5 | `movbe_dump_probe_c_sve` | **@1.45（狩猎 v3 FAIL#1）** | 首个锁定 122 的测试；SLF 失效签名+指针污染 SIGSEGV |
| 6 | `movbe_dump_probe_d_sve` | @2.5 | — |
| 7 | `movbe_dump_probe_e_sve` | @2.5 | — |
| 8 | `movbe_dump_probe_f_sve` | @2.5 | 多比特形态 |
| 9 | `movbe_dump_probe_g1_sve` | @2.5 | 多比特形态 |
| 10 | `movbe_dump_probe_g2_sve` | @2.5 | 多比特形态 |
| 11 | `movbe_dump_probe_h_sve` | @2.5 | — |
| 12 | `movbe_dump_probe_x_sve` | @2.5 | 全零签名+SIGSEGV |
| 13 | `movbe_dump_probe_xn_sve` | @2.5 | 10-16 halt 批首错 183.5ms 纪录 |
| 14 | `movbe_l1d_sve` | @2.1 | — |
| 15 | `movbe_dump_golden_sve` | @2.1 | — |

### 2. mrn 族 —— 7 项（读-改-写存储路径）

| # | 用例 | 首次检出 | 战绩摘要 |
|---|------|---------|---------|
| 16 | `mrn_pairs_sve` | @2.1 | 第 5 个锁定配方；"瞬态 load 错值"新形态（mrn 族首个） |
| 17 | `mrn_rmw_sve` | @2.1 | 119s/73 迭代检出 |
| 18 | `mrn_rmw_dump_sve` | @2.1 | 40s 检出 |
| 19 | `mrn_rmw_fwd_sve` | @2.1 | 518s 检出 |
| 20 | `mrn_rmw_diff_64k_sve` | @2.1 | 前批中断项坐实 |
| 21 | `mrn_rmw_nop_sve` | @2.1 | nop 族首检出（thread ttf 54ms） |
| 22 | `mrn_nuke_dense_sve` | @1.9 | **1.8G 低温独立通道**（阈值 ≤1.9）；@1.9 168/hr、1.8G 档 5 发 |

### 3. neon_rot_ldr_at_top 族 —— 15 项（load-at-top 读路径 = 敏感性核心族；@1.9 全族 15/15 秒级检出）

| # | 用例 | 首次检出 | 战绩摘要 |
|---|------|---------|---------|
| 23 | `neon_rot_ldr_at_top_sub_sve` | @1.9 | @1.9 94 发（1128/hr）；run1 振荡哨兵 2 发 |
| 24 | `neon_rot_ldr_at_top_mla_sve` | @1.9 | @1.9 80 发（960/hr）；@1.8 1 发 |
| 25 | `neon_rot_ldr_at_top_offdiag_sve` | @1.9 | @1.8 2 发 |
| 26 | `neon_rot_ldr_at_top_str3_sve` | @1.9 | @1.8 2 发 |
| 27 | `neon_rot_ldr_at_top_ldr4_sve` | @1.9 | @1.8 1 发（ttf 290s） |
| 28 | `neon_rot_ldr_at_top_rowmajor_dump_sve` | @1.9 | 1.8/1.7 异频批唯一检出（ttf 282s） |
| 29 | `neon_rot_ldr_at_top_rowmajor_gps_sve` | @1.9 | 五轮 R3 爆发窗 1 发 |
| 30 | `neon_rot_ldr_at_top_rowmajor_dualcmp_sve` | @1.9 | **1.8G 档第 2 高产**（15 发，峰 144/hr） |
| 31 | `neon_rot_ldr_at_top_str3_checkall_sve` | @1.9 | ★ **全战役最高产**：1.8G 档累计 148 发（39批 8 + 五轮 16 + run4-6 124）；峰 312/hr |
| 32 | `neon_rot_ldr_at_top_rowmajor_k5far_sve` | @1.9 | — |
| 33 | `neon_rot_ldr_at_top_rowmajor_k5inter_rand_sve` | @1.9 | — |
| 34 | `neon_rot_ldr_at_top_rowmajor_k3res_sve` | @1.9 | 五轮 R4 1 发（本次核验首确认细目） |
| 35 | `neon_rot_ldr_at_top_rowmajor_k7p_one_sve` | @1.9 | — |
| 36 | `neon_rot_ldr_at_top_rowmajor_k7p_rand_sve` | @1.9 | — |
| 37 | `neon_rot_ldr_at_top_rowmajor_k7p_hiham_sve` | @1.9 | — |

### 4. 本尊 —— 2 项（非 57 清单的历史锁定配方）

| # | 用例 | 首次检出 | 战绩摘要 |
|---|------|---------|---------|
| 38 | `neon_rot_ldr_at_top_rowmajor_sve` | @2.0（FAIL#3，10-09） | 第二个锁定测试 + 全核心方法论首个实证；姊妹机三代基线的 SVE 口 |
| 39 | `movbe_dump_probe_x`（非 SVE，arm64） | @2.0（FAIL#4，10-09） | 第三个锁定测试、首个非 SVE；单比特 xor=0x8000 |

---

## 二、基础级 —— 19 项（从未真检出）

### mrn 族 11 项
`mrn_nuke_sve`、`mrn_reloaded_sve`*、`mrn_flags_sve`、`mrn_rmw_diff_sve`、`mrn_rmw_nop1_sve`、`mrn_rmw_nop4_sve`、`mrn_nuke_2src_alu_sve`、`mrn_nuke_3src_alu_sve`、`mrn_nuke_4src_alu_sve`、`mrn_pairs_2src_alu_sve`、`mrn_reloaded_2src_alu_sve`*

### load/store 对照组 4 项（@1.9 全净 —— 反证 load-at-top 读路径才是敏感性核心）
`agu_stress_store_only_sve`、`neon_rot_store_only_sve`、`neon_rot_u8x16_sve`、`mem_disambig_alu_sve`

### arm0102 族 4 项（1.7~1.9 多档全净）
`arm0102_kreg_select_sve`、`arm0102_kreg_not_sve`、`arm0102_kreg_logic_sve`、`arm0102_fma_f32_sve`


---

## 三、判定排除说明（诚实脚注）

- **\*mrn_reloaded_sve / mrn_reloaded_2src_alu_sve**：历次"检出"信号经逐案核证均为**墙收**（rc=124/137/143-crash，确定性 ~361s 收尾超时，五轮批 6 次 + 1.7/1.8 档多次），yaml 零数据错——从未真检出。注意：10-22 的"37 检出配方清单"曾将 mrn_reloaded_sve 误计入，本名单已按一手台账纠正。
- **\*eigen_svd_cdouble_sve**：SIGABRT（code 6，全线程 mask 零错误消息，与 122 签名不符）+ ULP 假阳性（CPU32-123 几十核大面积 fail，非单核病灶特征）——CLAUDE.md 已知 Eigen/大核数限制，`-n 1` 总过。
- **insert_extract_sve**（狩猎 v3 FAIL#2）：128 线程共享 mem_buf 竞态假阳性，已裁决撤销（修复 commit 1023c841），不入池。
- 检出一律以 **cpu-mask 精确锁定 thread 122** 为准；全核跑 123 发（10-24/25 大爆发）已逐发核验 100% 落 122，零健康核误报。

---

## 四、使用建议（1.8GHz 档实测优先级）

1. **检出量排序**：`str3_checkall`(148) > `rowmajor_dualcmp`(15) > `mrn_nuke_dense`(5) > `sub`(4) > `offdiag`/`str3`/`rowmajor_dump`(各 2-3) > 其余 @1.9 档配方
2. **活跃窗是主导门控**：同配方同频同温度下检出率 0 ↔ 312/hr 时变（10-25 凌晨 100min 窗内 123 发实证）；**长窗全核 `str3_checkall` 连续形态**是已验证的高效猎杀形态
3. movbe 13 探针族在 1.8G 零检出（阈值 ∈(1.9,2.1]），1.8G 档狩猎勿选

---

## 附一：活跃级（机器可读名单，每行是“用例名 指令类”）

指令类共四种：`sve2`（需要 SVE2）、`sve`（第一代 SVE 即可）、`neon`（使用 NEON）、`nonsimd`（不使用 SIMD 指令）；
`sve2` 与 `sve` 同属 SVE 指令类。分级依据是每个用例在 sdcshield 仓库里的源码实际使用的指令。

来源有三处：0104 的 39 项（122 号核实测检出的用例，全部仍在册）；0102 登记册 `tests/cpu/0102_pattern/README.md`
里仓库中现有的 49 项；0203 的 CPU31 上检出过的 9 项。同一个用例在名单里只出现一次。
另有 13 项是按用户 2026-12-21 的要求加入的：`eigen_svd_fvectors_sve2`、`eigen_svd_sve2`、`eigen_svd_cdouble_sve2`、
`eigen_svd_cdouble_sve`、`arm0102_fma_f32_sve`、`eigen_svd_double`、`eigen_gemm_cdouble_dynamic_square_dump`、
`eigen_gemm_double_dynamic_square_dump`、`bit41_dram_stream_arm`、`mesh_upi_avx2_read_only_int`、
`fmov_train_gdroop_ldp_stp`、`fmov_train_gdroop_ldr_str`、`atomic_simd_128`。这 13 项没有真实检出的记录；
其中 `eigen_svd_cdouble_sve` 原来列在基础级，加入活跃级后不再列在基础级。

```
eigen_svd_fvectors_sve2 sve2
eigen_svd_sve2 sve2
eigen_svd_cdouble_sve2 sve2
movbe_sve sve
movbe_dump_sve sve
movbe_dump_probe_a_sve sve
movbe_dump_probe_b_sve sve
movbe_dump_probe_c_sve sve
movbe_dump_probe_d_sve sve
movbe_dump_probe_e_sve sve
movbe_dump_probe_f_sve sve
movbe_dump_probe_g1_sve sve
movbe_dump_probe_g2_sve sve
movbe_dump_probe_h_sve sve
movbe_dump_probe_x_sve sve
movbe_dump_probe_xn_sve sve
movbe_l1d_sve sve
movbe_dump_golden_sve sve
mrn_pairs_sve sve
mrn_rmw_sve sve
mrn_rmw_dump_sve sve
mrn_rmw_fwd_sve sve
mrn_rmw_diff_64k_sve sve
mrn_rmw_nop_sve sve
mrn_nuke_dense_sve sve
neon_rot_ldr_at_top_sub_sve sve
neon_rot_ldr_at_top_mla_sve sve
neon_rot_ldr_at_top_offdiag_sve sve
neon_rot_ldr_at_top_str3_sve sve
neon_rot_ldr_at_top_ldr4_sve sve
neon_rot_ldr_at_top_rowmajor_dump_sve sve
neon_rot_ldr_at_top_rowmajor_gps_sve sve
neon_rot_ldr_at_top_rowmajor_dualcmp_sve sve
neon_rot_ldr_at_top_str3_checkall_sve sve
neon_rot_ldr_at_top_rowmajor_k5far_sve sve
neon_rot_ldr_at_top_rowmajor_k5inter_rand_sve sve
neon_rot_ldr_at_top_rowmajor_k3res_sve sve
neon_rot_ldr_at_top_rowmajor_k7p_one_sve sve
neon_rot_ldr_at_top_rowmajor_k7p_rand_sve sve
neon_rot_ldr_at_top_rowmajor_k7p_hiham_sve sve
neon_rot_ldr_at_top_rowmajor_sve sve
eigen_svd_cdouble_sve sve
arm0102_fma_f32_sve sve
movbe_dump_probe_x neon
movbe_dump neon
movbe_l1d neon
movbe_dump_golden neon
movbe_dump_probe_xn neon
movbe_dump_probe_h neon
mrn_rmw_dump neon
mrn_rmw_fwd neon
eigen_gemm_float_dynamic_square neon
eigen_gemm_double_dynamic_square neon
eigen_gemm_cdouble_dynamic_square neon
eigen_gemm_double14 neon
eigen_svd neon
eigen_svd_double2 neon
eigen_svd_cdouble_noavx512 neon
memcpy1 neon
neon_rot_2src neon
neon_rot_store_only neon
neon_rot_u8x16 neon
neon_rot_ldr_at_top_rowmajor neon
neon_rot_ldr_at_top_rowmajor_dump neon
neon_rot_ldr_at_top_rowmajor_gps neon
neon_rot_ldr_at_top_rowmajor_dualcmp neon
neon_rot_ldr_at_top_rowmajor_k5far neon
neon_rot_ldr_at_top_rowmajor_k5inter_rand neon
neon_rot_ldr_at_top_rowmajor_k7p_rand neon
neon_rot_ldr_at_top_rowmajor_k7p_one neon
neon_rot_ldr_at_top_rowmajor_k7p_hiham neon
neon_rot_ldr_at_top_rowmajor_k3res neon
neon_rot_ldr_at_top_rowmajor_fp64_dump neon
core179_kernel_sdc_repro neon
neon_rot_ldr_at_top_str3_checkall neon
eigen_svd_double neon
eigen_gemm_cdouble_dynamic_square_dump neon
eigen_gemm_double_dynamic_square_dump neon
bit41_dram_stream_arm neon
mesh_upi_avx2_read_only_int neon
fmov_train_gdroop_ldp_stp neon
fmov_train_gdroop_ldr_str neon
movbe nonsimd
mrn_rmw nonsimd
mrn_rmw_diff nonsimd
mrn_rmw_diff_64k nonsimd
mrn_rmw_nop nonsimd
mrn_rmw_nop1 nonsimd
mrn_rmw_nop4 nonsimd
mrn_reloaded_2src_alu nonsimd
mrn_pairs_2src_alu nonsimd
mrn_nuke_2src_alu nonsimd
mrn_nuke_3src_alu nonsimd
mrn_nuke_4src_alu nonsimd
mrn_nuke_dense nonsimd
mem_disambig_alu nonsimd
agu_stress_2src nonsimd
agu_stress_store_only nonsimd
locv_b2_mrn_pair_interleave nonsimd
locv_b0_mrn_pair_base nonsimd
addr_shadow_chase neon
chase_neon_mlp_k2 neon
rw_double_read neon
memcpy1_neon neon
gpr_load_mlp_storm_reread3 nonsimd
rw_l2_slide nonsimd
rw_l2_slide_rnd nonsimd
sync_gpr_burst nonsimd
gpr_load_mlp_storm_reread2 nonsimd
atomic_simd_128 nonsimd
```

按指令类统计：SVE2 类 3 项，SVE 类 40 项，NEON 类 43 项，非 SIMD 类 24 项，共 110 项。

## 附二：adapt 系列（机器可读名单）

自适应的模块化用例。活跃级都没有检出时，使用这里的全部用例。

```
adaptive_ldp_stp
adaptive_ldp_stp_0203
adaptive_ldp_stp_intr
adaptive_ldp_stp_intr_l2
adaptive_l3_sdc
adaptive_mem_sdc
```

## 附三：没有列入的用例

0102 登记册里的下列用例没有列入，因为 sdcshield 仓库里没有它们，或者只有 SVE 版本（SVE 版本已经在名单里）：

`eigen_gemm_float_dump`, `eigen_gemm_double_dump`, `eigen_gemm_cdouble_dump`, `neon_rot_ldr_at_top_rowmajor_str3_checkall`, `neon_rot_ldr_at_top_rowmajor_str3`, `neon_rot_ldr_at_top_rowmajor_sub`, `neon_rot_ldr_at_top_rowmajor_mla`, `neon_rot_ldr_at_top_rowmajor_offdiag`, `neon_rot_ldr_at_top_rowmajor_ldr4`, `arm0102_kreg_select`, `arm0102_kreg_not`, `arm0102_fma_f32`, `arm0102_kreg_logic`, `locv_b0`

0203 目录（`tests/cpu/0203_pattern/`、`tests/cpu/0203_pattern_str/`）里其余的用例，是按照 panic 现场形状设计的假设性激发用例，
没有真实检出的记录，所以没有列入活跃级；需要时可以把它们加进上面的名单。
