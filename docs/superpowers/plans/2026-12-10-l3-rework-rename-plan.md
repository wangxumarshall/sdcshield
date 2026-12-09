# 总纲计划书：L2/L3 覆盖战役"误杀"测试用例平反（2026-12-10）

用户口径（2026-12-10 原话裁定）：当时指令 = ①迁移有 L2/L3 效果的文件 +
②对"名义测 L2/L3 实际检测不达 L2/L3"的用例**加入**检测功能。裁决规则：
**迁移类保留现名不动；改造类（原逻辑被改写/覆盖）找回修改前原版，按其
真实功能改名（后缀反映功能）**。下一步（用户预告）：只改名/恢复文件，
零代码逻辑改动。

## 一、嫌疑集圈定方法与结论

战役窗口 2026-11-16~11-19（L3 覆盖战役：99f5e49f 目录统一 → 6b366c3f /
65678e8c / a394c301 / e059e9f1 / 8b9f3253 五波能力改造 → 1eb9ea31
element-exact 收口）。取六波全部 tests/ 内容级 M 文件并集（46 条路径），
用 `--follow` 穿越改名取每件**真实出生日期**：

- **战役前老测试（存在"修改前原版"可还原）＝ 21 件 → 误杀候选**
- 战役期新建（11-18 生，adaptive_l3_sdc 及 11 件 FP64 孪生）＝ 12 件，
  无初版可还原，**排除**
- locv_b_pair_remote_store（11-02 生）的 10 行改 = volatile→atomic
  数据竞争修复（T10 类），**非检测逻辑替换，排除**
- 1eb9ea31 **删除的 4 件 FP64**（avx2/avx512 read_only、sse read_L3/
  read_only 的 _neon_fp64）：**用户已裁决维持删除（2026-12-10）**。
  定罪链：① 删除时刻对存活孪生逐字节 100% 重复（同刻 diff 0 行）；
  ② 对现存树功能 100% 被包含——同载荷/几何/数据域（mrl_dist 0.5-
  multiples 精确域）/纯只读激发流（0 store），现存 avx2/avx512_
  read_L3_neon_fp64 为 element-exact veor 校验，检测集严格包含 sum
  校验（sum 盲的自补置换类 veor 也抓）；③ 出生即战役期复制体
  （2cbb8b8a 11-18 生、同日 1eb9ea31 删），非 21 件案那类战役前原版；
  ④ 无逻辑缺陷但恢复零检测增益。pristine blob 留档
  /home/sdc/xupeng/l3-rework-restore/archive/。

## 二、逐件阅读记录（初版 → 现役检测机制对照 + 功能后缀）

四类功能形态（后缀即功能标签，全 21 件无一例外入类）：

### 形态 1 `_immrd`（immediate read-back：写后立即读回校验）— 8 件

| # | 测试（现役名） | 初版机制（读毕记录） | 还原名 |
|---|---|---|---|
| 1 | mesh_upi_avx2_write_only_int | 私有 4MB 窗：随机数→vst1q→vld1q 立即读回→标量比对（store 转发窗校验；v1=098d4aaa） | mesh_upi_avx2_write_only_int_immrd |
| 2 | llcstress | 随机带 store→立即 load back 逐 qword 校验（LLC 流量应力 + LSU 转发窗校验） | llcstress_immrd |
| 3 | llcstress_neon | 同上 NEON 形态 | llcstress_neon_immrd |
| 4 | llcstress_neon_fp64 | 同上 FP64 形态 | llcstress_neon_fp64_immrd |
| 5 | llc_randomized_load | 随机索引 LLC 读压力 + store→LSU 转发 load-back 位级 memcmp | llc_randomized_load_immrd |
| 6 | llc_uniform_load | 均匀扫描 LLC 读压力 + 同上立即校验窗 | llc_uniform_load_immrd |
| 7 | llc_randomized_load_neon | 同 5 的 NEON 形态 | llc_randomized_load_neon_immrd |
| 8 | llc_uniform_load_neon | 同 6 的 NEON 形态 | llc_uniform_load_neon_immrd |

### 形态 2 `_sumrd`（sum-aggregate verified：聚合和校验读/写协议）— 8 件

| # | 测试（现役名） | 初版机制 | 还原名 |
|---|---|---|---|
| 9 | mesh_upi_avx2_read_only_int | 共享数组读流 + local_sum 累加 vs golden_sum（对置换类损坏盲） | mesh_upi_avx2_read_only_int_sumrd |
| 10 | mesh_upi_avx512_asymm_read_only_int | 同上非对称形态 | …avx512_asymm_read_only_int_sumrd |
| 11 | mesh_upi_sse_read_only_int | 读流 sum 校验 + store→reload vceqq 向量比对混合 | mesh_upi_sse_read_only_int_sumrd |
| 12 | mesh_upi_avx2_read_L3_int | L3 尺度读流 + sum 校验 | mesh_upi_avx2_read_L3_int_sumrd |
| 13 | mesh_upi_avx512_asymm_read_L3_int | 同上非对称形态 | …avx512_asymm_read_L3_int_sumrd |
| 14 | mesh_upi_sse_read_L3_int | 同上 SSE 命名形态 | mesh_upi_sse_read_L3_int_sumrd |
| 15 | mesh_upi_avx512_asymm_write_only_int | 共享数组写者/读者块竞争+轮屏障协议，读者 sum 校验（6b366c3f 对其仅做 4KB→4MB 几何扩容、协议逐句保留——几何扩容属"迁移有 L3 效果"合法范畴，但其后 1eb9ea31 把 sum 校验换 element-exact = 改造） | …avx512_asymm_write_only_int_sumrd |
| 16 | mesh_upi_sse_write_only_int | 同 15 形态（含 vceqq 向量比对） | mesh_upi_sse_write_only_int_sumrd |

### 形态 3 `_immcmp`（immediate whole-block compare：拷贝后整块立即比对）— 2 件

| # | 测试（现役名） | 初版机制 | 还原名 |
|---|---|---|---|
| 17 | memcpy_l3_cache_size | L3 尺寸块拷贝后 dst vs src 整块 memcmp + store_buf vs dst 一致性 memcmp | memcpy_l3_cache_size_immcmp |
| 18 | memcpy_l3_cache_size_neon | 同上 NEON 形态 | memcpy_l3_cache_size_neon_immcmp |

### 形态 4 `_poufetch`（PoU-served refetch execution：清缓存后经 PoU 重取执行校验）— 3 件

| # | 测试（现役名） | 初版机制 | 还原名 |
|---|---|---|---|
| 19 | l3_execute | __builtin___clear_cache 后重取执行 vs init 位快照——重取经 PoU（L2 供数，20c3e913 描述诚实化已如实标注） | l3_execute_poufetch |
| 20 | l3_execute_neon | 同上 NEON 形态 | l3_execute_neon_poufetch |
| 21 | l3_execute_neon_fp64 | 同上 FP64 形态 | l3_execute_neon_fp64_poufetch |

（现役版检测机制统一为：两遍式/延迟全量重读 + init-time golden 副本
逐元素比对（mesh 家族）／dc civac 逐行逐出后重取（l3_execute）／
滑窗 element-exact（memcpy_l3）——现役名与现役功能相符，**不改现役名**。）

## 三、统计数字（报请裁断）

- **需要还原初版 + 改名：21 件**（8 immrd + 8 sumrd + 2 immcmp + 3 poufetch）
- 4 件被删真复制体（mesh FP64 read 族）——用户已裁决维持删除（2026-12-10），定罪链见上
- 排除：12 件战役期新建（无初版）、locv_b_pair_remote_store（atomic 修复非改造）

## 四、下一步（待用户发令后执行；只改名，不改代码逻辑）

1. 逐件 `git show <初版 commit>:<旧路径>` 提取初版 → 落
   `tests/cpu/L3_cache_920/`，按上表命名（id 与文件名同步改，DECLARE_TEST
   id 后缀同加）；
2. 初版文件登记 meson + short-id 重新生成（generate-short-ids.pl）；
3. 每件 md5 门（提取后与 git blob 对账）+ build 零警告 + 冒烟注册门
   （--list-tests 命中新名）+ zstd19 回归；
4. 零热循环逻辑改动——初版内容原样进树，只动 id/文件名/描述行中的
   名字字段（描述行末尾加形态标签）。

## 五、诚实边界

- 初版还原后与现役版**同 id 前缀不同后缀**，注册无冲突；但两套形态
  并存会让 L3_cache_920 计数 +21（PROD/BETA 口径按初版原 quality 级），
  README 计数链须同步——属"下一步"连带义务，如实记账。
- 形态标签是功能描述（immediate read-back / sum-aggregate / immediate
  whole-block compare / PoU-served refetch），非贬义：初版形态是历史
  检测面（转发窗/聚合盲区），保留价值 = 形态覆盖连续性 + 复现历史
  实验条件（若初版形态曾参与历史战役/命中）。
- 本计划书基于逐件 diff 阅读成书；执行前每件再过一道提取 md5 门。
