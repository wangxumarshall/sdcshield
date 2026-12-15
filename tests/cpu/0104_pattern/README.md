# 0104 本机 SDC 有效检出测试用例清单（2026-09-18 → 2026-12-15）

**结论：41 个测试用例在本机（0104，Kunpeng 920 / 128 核）经日志实证有效检出 SDC，
检出全部精确锁定 CPU 122（MPIDR `0x0900060200`，package 1 / numa 3 / core 292）。**
其中 38 个为数据错形态（yaml 内 `level: error` 数据比对失败，合计 3871 条事件记录），
3 个为崩溃形态（thread 122 精确归属 + 指针污染型 SIGSEGV，战役当时已裁决计入检出）。
另有 2 组异常（10-12 cpu0 确定性错值簇、11-27 memcpy2_neon stlf-partial）**未裁决，不计入**。

- 统计口径：以 yaml `fail/crash` 块 + 数据错消息为准（含 fracture 重试块，事件数≠独立故障数）；
  线程归属取 yaml `thread:` 编号 / `cpu-mask`。10-31 风扇批 cpuset=64-123，其 thread 58 = CPU 122。
- 日期为 yaml 内 UTC 时间戳；批目录名为本地时间（UTC+8），两者可差一天。
- 日志范围（本次全盘普查，6023 个 yaml / 约 280 万条测试记录）：
  - `sdc_hunt_logs/`（本仓库，57 GB，9-22 → 11-17 全部批次，5183 yaml）
  - 本仓库根目录散件 `sdcshield-2026*.yaml`（9-18 → 10-12，50 个）
  - `/home/sdc/sdc-hunt-report/`（0104 stress-ng 战役轮转日志；其自身**新发现 0 / KNOWN_HIT 0**，
    失败全为 TOOLDEFECT/FALSEPOS，见 §5）
  - `/home/sdc/wangxu/fleet/pr341/`、`/home/sdc/wangxu/sdcshield-main/`（PR 验证/开发树）
  - `/home/sdc/adaptive_repro/`（11-28 复现尝试，无新检出）
  - 本机**未发现独立 opendcdiag 二进制或日志树**；sdcshield 即 OpenDCDiag fork，日志同格式。
    `/home/wangxu/xlsdft/sdc-repro-20260918/` 的日志属**姊妹机**（192 核、CPU139/NUMA3，
    179 案例复现），非本机，已排除。

## 1. movbe 族（16 个）——字节交换往返 + dump 探针

源码：`tests/cpu/sve/core179/`（movbe_dump_probe_x 为 NEON 版）。
错值签名：`actual=0x00000000` 全零（@2.5 GHz 37 事件中占 84%）+ 多比特垃圾（16%）；
伴生 SIGSEGV 37/37 同址 `sdcshield+0xf68a0`，FAR=`0x7e4f940006d`（SLF 转发失效 + 指针污染）。
频率条件（同频档）：阈值 ∈(1.9, 2.1] GHz —— @2.5 全族 13/13 秒级检出（首错 13~64 s）、
@2.3 25 s、@2.1 25~850 s、@1.9 391 min 全净、@1.7 2 h 全净。
首个锁定检出：9-26 狩猎 v3（122@1.45 + 其余 2.9 异频）probe_c 仅 bit122 错（FAIL#1）。

| 测试 ID | 数据错事件 | 首检..末检 (UTC) | 代表批次 |
|---|---:|---|---|
| movbe_dump_probe_c_sve | 10 | 09-26..10-16 | 2026-09-24-hunt-all128-122cap1450（FAIL#1） |
| movbe_sve | 6 | 10-15..10-16 | 2026-10-15-122at2500-57sve-30min |
| movbe_dump_probe_a_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_b_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_d_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_f_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_g2_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_h_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_x_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_sve | 4 | 10-15..10-16 | 同上 |
| movbe_dump_probe_e_sve | 3 | 10-15..10-16 | 同上 |
| movbe_dump_probe_g1_sve | 3 | 10-15 | 同上 |
| movbe_dump_probe_xn_sve | 2 | 10-16 | 2026-10-16-122at2500-remaining45-sdchalt（首错 183.5 ms） |
| movbe_dump_probe_x（NEON） | 1 | 10-09 | 2026-10-09-freq2000-allcore-batch（FAIL#4，单比特 xor=0x8000） |
| movbe_dump_golden_sve | 1 | 10-16 | 2026-10-16-2100allcpu-42sve-skip |
| movbe_l1d_sve | 1 | 10-16 | 同上 |

## 2. neon_rot_ldr_at_top 族（17 个）——load-at-top 读路径

源码：`tests/cpu/sve/core179/`。错值签名：**瞬态 load 错值**（memcmp 读出错值而内存内容全对，
load-return 路径直接证据；mrn_pairs 源码核验确立），多比特；str3_checkall 爆发态
slot_mask=0x7（持续多槽）。
频率/温度/负载条件：阈值 ≤1.9 GHz 层（@1.9 ttf 0.2~2.2 s；neon_rot 主族阈值 ∈(1.8,1.9]，
@1.8 稀发）；温度通道需 ≥~70 °C × 独立活跃窗双条件（非 0/1 开关）；负载形态需
**全核同构 neon 洪流**（11-01 三臂 + 32 核剂量点：1/4/32 核 ≈0，128 核 75 发/h）。
str3_checkall 为 @1.8 GHz 最高产检出器：11-06 风扇 AUTO 臂 3 h 492 真发（≈164/hr，
ttf 中位 8 s）；11-05 fan40 @95 °C 290/hr；FAN100 冷臂（69 °C）0 发。

| 测试 ID | 数据错事件 | 首检..末检 (UTC) | 代表批次 |
|---|---:|---|---|
| neon_rot_ldr_at_top_str3_checkall_sve | 2330 | 10-17..11-11 | 2026-11-06-fan-auto-vs-fan100-checkall-6h |
| neon_rot_ldr_at_top_str3_checkall_fp64_sve | 1111 | 11-08..11-11 | 2026-11-11-fp64checkall-auto-3x1h |
| neon_rot_ldr_at_top_sub_sve | 124 | 10-17..10-30 | 2026-10-23-tempcycle-lowhigh-122sub-1h |
| neon_rot_ldr_at_top_mla_sve | 105 | 10-17..10-19 | 2026-10-19-sdcfreq-39recipes-1900-5min |
| neon_rot_ldr_at_top_rowmajor_dualcmp_sve | 56 | 10-17..10-31 | 2026-10-31-fan100-vs-auto-dualcmp |
| neon_rot_ldr_at_top_offdiag_sve | 49 | 10-17..10-30 | 2026-10-19-sdcfreq-39recipes-1900-5min |
| neon_rot_ldr_at_top_rowmajor_dump_sve | 3 | 10-17..10-19 | 2026-10-18-sdcfreq-39recipes-5min（12/hr，ttf 282 s） |
| neon_rot_ldr_at_top_str3_sve | 3 | 10-17..10-20 | 2026-10-17-1900allcpu-32sve-skip |
| neon_rot_ldr_at_top_ldr4_sve | 2 | 10-17..10-19 | 同上 |
| neon_rot_ldr_at_top_rowmajor_gps_sve | 2 | 10-17..10-20 | 同上 |
| neon_rot_ldr_at_top_rowmajor_k3res_sve | 2 | 10-17..10-20 | 同上 |
| neon_rot_ldr_at_top_rowmajor_sve | 1 | 10-09 | 2026-10-09-freq2000-allcore-batch（FAIL#3，全核心方法论首验） |
| neon_rot_ldr_at_top_rowmajor_k5far_sve | 1 | 10-17 | 2026-10-17-1900allcpu-32sve-skip |
| neon_rot_ldr_at_top_rowmajor_k5inter_rand_sve | 1 | 10-17 | 同上 |
| neon_rot_ldr_at_top_rowmajor_k7p_hiham_sve | 1 | 10-17 | 同上 |
| neon_rot_ldr_at_top_rowmajor_k7p_one_sve | 1 | 10-17 | 同上 |
| neon_rot_ldr_at_top_rowmajor_k7p_rand_sve | 1 | 10-17 | 同上 |

注：`neon_rot_ldr_at_top_sve`（基版）仅有 10-12 cpu0 簇事件（§5 未裁决），无 122 锁定记录，不入本表。

## 3. mrn 族（7 个）——read-modify-write / nuke 序列

源码：`tests/cpu/sve/core179/`。@2.1 GHz 同频档检出（10-16 42sve-skip / 34sve-skip 批）；
mrn_nuke_dense 为 ≤1.9 GHz 低温稀发独立通道（与 neon_rot 温度通道不同）。

| 测试 ID | 形态 | 事件 | 首检..末检 (UTC) | 代表批次 |
|---|---|---:|---|---|
| mrn_nuke_dense_sve | 数据错（+62 伴生崩溃块） | 15 | 10-17..11-09 | 2026-10-17-1900allcpu-32sve-skip（@1.9 首检，ttf 29 s） |
| mrn_pairs_sve | 数据错（mismatched 0/1024 异常签名） | 1 | 10-16 | 2026-10-16-2100allcpu-44sve-sdcstop（第 5 个锁定配方，ttf 113 ms） |
| mrn_rmw_diff_64k_sve | 数据错 | 1 | 10-16 | 2026-10-16-2100allcpu-34sve-skip（10-17 晚续跑，ttf 5.0 s，前批中断项坐实） |
| mrn_rmw_nop_sve | 数据错 | 1 | 10-16 | 同上（ttf 54 ms，nop 族首检出） |
| mrn_rmw_sve | 崩溃：thread 122 SIGSEGV，FAR 污染 | 1 | 10-16 | 2026-10-16-2100allcpu-42sve-skip |
| mrn_rmw_dump_sve | 崩溃：thread 122 SIGSEGV，FAR=0xffff00002fa0 | 1 | 10-16 | 同上 |
| mrn_rmw_fwd_sve | 崩溃：thread 122 SIGSEGV，FAR=0xffff14002e20 | 1 | 10-16 | 同上 |

崩溃形态 3 项的 yaml `cpu-mask` 均精确指向 122、core-dump: true，libc 内 SIGSEGV +
非规范污染指针，与 movbe 族指针污染同谱系；战役当时按检出裁决（数据错文本未及落盘即被
panic #7 杀批，console 仅存崩溃记录）。

## 4. adaptive_mem_sdc（1 个）——自适应内存组合探针

源码：`tests/cpu/misc/adaptive_mem_sdc_sve.cpp`。11-17 全 128 核 @1.8 GHz 1 h 有效性批：
1 发数据错，thread 122，combo#21 `[SVE/vl32B/int/ldr3/str2/sub] data miscompare`
（`sdc_hunt_logs/2026-11-17-adaptive-mem-sdc-1h/adaptive_1h.yaml`）。
其余 3690 个 crash 块均为 SIGQUIT 墙收（良性，不计）。

## 5. 排除项与未裁决异常（不计入有效检出）

| 项 | 日期 | 裁决 |
|---|---|---|
| insert_extract_sve（CPU 7） | 09-26 | **假阳性已撤销**：共享 mem_buf 128 线程竞态（修复 1023c841），"第二坏核"不成立 |
| sve_rot_ldr_at_top_rowmajor / _k3res / _k7p_*（无 _sve 后缀，0104 战役部署二进制） | 10-17..11-03 | **TOOLDEFECT 软件缺陷**：store 目标偏移错位一格，全核全 seed 确定性 fail（sdc-hunt-report/TOOLDEFECT_20261017_2312、20261018_0155、20261018_082456） |
| eigen_svd_cdouble_sve / sleef_sve | 09-18、10-17..10-18 | **软件缺陷**：VL 不匹配（tests_sve 编译 128 vs 宿主 256）+ 数据值被当指针解引用，FAR 随 seed 变化的 IEEE754 位模式（SDC_EVENT_20261017_164929 + DISPOSITION）；10-17 批 #57 eigen_svd SIGABRT 同不计 |
| spinlock_add_neon（pr341 验证） | 11-01..11-04 | **自测注入**：`-O selftest=data` 故意注入 + knob 负测试，非 SDC |
| ipsec_aes128_cbc_hmac_sha1_sse | 09-19 | 配置错误：datasize knob invalid（512 低于下限 1024），非数据错 |
| selftest_inject_idle / selftest_logs_getcpu | 11-17 | 框架自测 init 失败，非 SDC |
| zstd19 / mrn_reloaded_sve / openblas_cgemm 等 SIGQUIT/墙收 | 多批 | 良性收割（rc=124/137，零数据错） |
| 11-05 fan40 批 7 发 EACCES | 11-05 | **假阳性**：/var/tmp root 残留 .bin 撞 PID 误判（11-06 修正，SDC 计数以 yaml fails≥1 为准） |
| 0104 战役 E1（state_wide.txt 瞬态 ENOENT） | 10-19 | 归因未明，非测试用例检出 |
| **10-12 深夜 -n 1 cpu0 确定性错值簇（19 测试 ×11 重试）** | 10-12 UTC | **未裁决**：swizzle/mite/acl_gemm/gmp_bigadd/movdq2q/arm0102_fma_f32/arm0102_kreg_not/agu_stress_2src/mem_disambig_alu/mesh_upi_write_only_int/neon_rot_2src/neon_rot_u8x16/neon_rot_ldr_at_top_sve/mla/rowmajor_sve/movbe_sve/mrn_nuke/mrn_reloaded/mrn_rmw 全部单线程 cpu0、index 0、同 seed 重试逐字复现（如 swizzle xor=0x001e0000、acl golden=inf actual=-1）。同版本串二进制次日 @1.7 GHz 全核批中 arm0102 两项全 pass（STATUS.txt #54/#56），swizzle 等未再入全核批。cpu0 无任何战役确认故障史 → 疑似构建/环境软件因素，**不计入确认检出，待裁决**（散件 yaml 全保留于仓库根目录） |
| **memcpy2_neon stlf-partial（wangxu 开发树）** | 11-27 | **未裁决**：`-n 1` cpu0，ttf 42.6 s，`got=83 want=1e`（STLF 部分转发错值签名，无 selftest 注入标记）；后续 12 h 复现/pin122 尝试 stopped/incomplete（out/memcpy2_neon_repro、pin122 summary.csv），无裁决文档。测试当时在开发中，待裁决 |
| 09-21 movbe_dump_probe_c_sve cpu0 字节序反转错值 | 09-21 | 移植开发期软件缺陷形态（actual=输入字节反序，确定性），非狩猎检出 |

## 6. 复现要点（供后续实验引用）

- 全核心 + 随机 seed 为默认方法论（单核应力不足以复现，2026-10-09 裁定）；
  122 上线只能用用户手动 cppc-prewrite 方法（纪律记忆 cpu122-online-user-method-only）。
- 频率档：movbe 族阈值 ∈(1.9,2.1]；neon_rot 主族 ∈(1.8,1.9]；str3_checkall @1.8 高产但需
  温度 ≥~70 °C + 活跃窗 + 全核同构负载；1.7 GHz 档历史全净。
- 检出即停批脚本范式：`sdc_hunt_logs/2026-10-16-*` 各批；日志判定规则 v2
  （level:error / exit:interrupted / rc≥128，防裸词误报）。
- 12-08 的 B0104-CPU122-online-attempt 证据包为上线尝试配置快照，无测试检出；
  截至 2026-12-15 无 12 月新增用例检出。

> 本文档由 2026-12-15 全盘日志普查生成（扫描 /home/sdc + /home/wangxu 全部 sdcshield yaml，
> 逐块解析 result/线程归属/错误文本）；事件明细可复算：普查 TSV 存 /tmp/sdc_census.tsv、
> /tmp/sdc_fails_detail.tsv（会话临时文件，重启即失，如需长期保留请另行归档）。## 7. 按 SDC 触发频率排序（2026-12-16 补记）

**口径**：触发率 = 确认检出事件数 ÷ 该用例全部日志的实际运行时长（yaml `test-runtime` 求和，
毫秒单位已换算；含 pass 运行与全频率档，`analyze_keep/` 副本已去重）。事件含 fracture 重试块。

**读表须知（重要）**：
- 触发率强烈依赖频率/温度/负载条件，跨档平均只作总览；「最快档」列给出该用例历史最高档率。
- 检出即停/即杀批（halt/skip）的分母≈首错时间，其率≈1/ttf，是「多快触发」而非持续产出率；
  单事件用例的率噪声极大，只作量级参考。持续高产率以连续运行批为准（见下表后注）。
- 1.7 GHz 及以下、FAN100 冷臂（69 °C）历史零检出，这些时长计入分母会拉低平均率。

| 排名 | 测试 | 事件 | 累计时长 h | 平均触发率 /h | 最快档（率 /h） |
|---:|---|---:|---:|---:|---|
| 1 | neon_rot_ldr_at_top_mla_sve | 105 | 1.21 | 86.91 | 1.9档（1082.7） |
| 2 | neon_rot_ldr_at_top_str3_checkall_fp64_sve | 1111 | 13.44 | 82.69 | 1.8档（82.7） |
| 3 | neon_rot_ldr_at_top_str3_checkall_sve | 2330 | 41.66 | 55.93 | 1.9档（181.1） |
| 4 | neon_rot_ldr_at_top_offdiag_sve | 49 | 2.62 | 18.69 | 1.9档（1099.7） |
| 5 | neon_rot_ldr_at_top_sub_sve | 124 | 6.70 | 18.51 | 1.9档（836.7） |
| 6 | neon_rot_ldr_at_top_rowmajor_dualcmp_sve | 56 | 8.73 | 6.42 | 1.9档（677.3） |
| 7 | neon_rot_ldr_at_top_rowmajor_dump_sve | 3 | 0.88 | 3.43 | 1.9档（1281.6） |
| 8 | neon_rot_ldr_at_top_str3_sve | 3 | 1.11 | 2.69 | 1.9档（725.5） |
| 9 | movbe_dump_probe_x_sve | 4 | 1.68 | 2.38 | 2.1档（143.9） |
| 10 | movbe_dump_probe_h_sve | 4 | 1.69 | 2.37 | 2.1档（72.0） |
| 11 | movbe_sve | 6 | 2.57 | 2.34 | 2.3档（179.4） |
| 12 | neon_rot_ldr_at_top_ldr4_sve | 2 | 0.87 | 2.29 | 1.9档（294.0） |
| 13 | movbe_dump_probe_f_sve | 4 | 1.76 | 2.27 | 2.1档（222.6） |
| 14 | movbe_dump_probe_d_sve | 4 | 1.76 | 2.27 | 2.1档（143.8） |
| 15 | neon_rot_ldr_at_top_rowmajor_gps_sve | 2 | 0.88 | 2.27 | 1.9档（242.1） |
| 16 | movbe_dump_probe_g2_sve | 4 | 1.77 | 2.25 | 2.1档（11.4） |
| 17 | neon_rot_ldr_at_top_rowmajor_k3res_sve | 2 | 0.90 | 2.22 | 1.9档（337.5） |
| 18 | mrn_nuke_dense_sve | 15 | 7.61 | 1.97 | 1.9档（26.3） |
| 19 | movbe_dump_probe_xn_sve | 2 | 1.02 | 1.95 | 2.1档（143.8） |
| 20 | movbe_dump_probe_e_sve | 3 | 1.60 | 1.88 | 2.1档（143.8） |
| 21 | movbe_dump_probe_b_sve | 4 | 2.26 | 1.77 | 2.1档（88.1） |
| 22 | movbe_dump_probe_g1_sve | 3 | 1.80 | 1.67 | 2.5档（4.5） |
| 23 | movbe_dump_sve | 4 | 2.50 | 1.60 | 2.1档（178.4） |
| 24 | movbe_dump_probe_a_sve | 4 | 2.55 | 1.57 | 2.5档（4.5） |
| 25 | neon_rot_ldr_at_top_rowmajor_k7p_rand_sve | 1 | 0.79 | 1.26 | 1.9档（439.3） |
| 26 | neon_rot_ldr_at_top_rowmajor_k7p_hiham_sve | 1 | 0.80 | 1.26 | 1.9档（94.3） |
| 27 | movbe_dump_probe_c_sve | 10 | 8.45 | 1.18 | 2.1档（143.9） |
| 28 | neon_rot_ldr_at_top_rowmajor_k7p_one_sve | 1 | 0.85 | 1.18 | 1.9档（19.8） |
| 29 | movbe_dump_golden_sve | 1 | 0.87 | 1.15 | 2.1档（712.2） |
| 30 | neon_rot_ldr_at_top_rowmajor_k5inter_rand_sve | 1 | 0.88 | 1.14 | 1.9档（110.5） |
| 31 | neon_rot_ldr_at_top_rowmajor_k5far_sve | 1 | 0.89 | 1.12 | 1.9档（55.3） |
| 32 | mrn_pairs_sve | 1 | 0.98 | 1.02 | 2.1档（9.2） |
| 33 | movbe_l1d_sve | 1 | 1.00 | 1.00 | 2.1档（478.1） |
| 34 | mrn_rmw_dump_sve | 1 | 1.00 | 0.99 | 2.1档（115.4） |
| 35 | mrn_rmw_nop_sve | 1 | 1.02 | 0.98 | 2.1档（182.9） |
| 36 | mrn_rmw_fwd_sve | 1 | 1.14 | 0.88 | 2.1档（8.1） |
| 37 | mrn_rmw_diff_64k_sve | 1 | 1.83 | 0.55 | 2.1档（1.2） |
| 38 | movbe_dump_probe_x | 1 | 2.42 | 0.41 | 2.0档（13.9） |
| 39 | neon_rot_ldr_at_top_rowmajor_sve | 1 | 3.04 | 0.33 | 2.0档（3.0） |
| 40 | mrn_rmw_sve | 1 | 9.28 | 0.11 | 2.1档（32.3） |
| 41 | adaptive_mem_sdc | 1 | 13.55 | 0.07 | 1.8档（0.1） |

**连续运行批的持续产出率（实测锚点）**：
- str3_checkall_sve @1.8 GHz 风扇 AUTO 热臂（86 °C）：492 发/3 h ≈ **164/h**（11-06，ttf 中位 8 s）；
  fan40 @95 °C ≈ **290/h**（11-05）；FAN100 冷臂 69 °C = **0**（3 h 零发）。
- str3_checkall_fp64_sve @1.8 GHz：**82.7/h**（11-08..11-11 连续批，1111 发/13.4 h）。
- mla_sve @1.9 GHz：5 min 窗 104 发 ≈ **1000/h** 量级（10-19 批，80/80 迭代检出；窗短，量级参考）。
- movbe 族 @2.5 GHz：13/13 全检出、首错 13~64 s（≈每台每 30 min 窗 2-3 事件）；@2.1 GHz 25~850 s；
  @1.9 GHz 391 min 零发——movbe 族是「高频档必触发」型，不是持续高产型。

**结论**：持续检出能力排序 = str3_checkall（int）> str3_checkall_fp64 > mla/sub/offdiag/dualcmp（@1.9 秒级）
> mrn_nuke_dense（稀发独立通道）> movbe 族（≥2.1 GHz 档秒级必触发）> 其余单发配方。
mrn_rmw 系崩溃形态与 adaptive_mem_sdc 为低频/单发，作补充探针而非主力。
