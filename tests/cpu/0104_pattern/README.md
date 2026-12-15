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
> /tmp/sdc_fails_detail.tsv（会话临时文件，重启即失，如需长期保留请另行归档）。