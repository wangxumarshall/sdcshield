# 0203_old — 0203_pattern 40 件第一版存档套件

**日期**：2026-12-08（用户裁决）
**地位**：第一版原样存档——用户原话："第一版……他们是有效的……新建一个
tests/cpu/0203_old 放到这个文件夹下，他们的名称也添加 old 后缀。"

## 1. 第一版口径（定义）

每件取其**创建提交**（`git diff-filter=A` 机械派生，40/40 adds=1 已核）
的原样字节；除 `DECLARE_TEST` id 与文件名加 `_old` 后缀外**逐字节等于
第一版**（提取脚本内置 diff 断言门逐件核过：唯一差异行 = id 后缀行）。
共享头 5 个（agu/dep/rot/rw_slide/wr_shared.h）自创建后零修改，原名随迁。

## 2. 两个例外（如实）

1. **rw_ldp_stp_1to1_old**：创建提交 2f1b98f7（12-07 14:30）误带 G3
   注入残留（`rounds==5 && i==0 dst[0]^=1`，2463f5d0 提交信息自述）——
   该版本会假红，非有效态；取 14:47 清理版 **2463f5d0** 为首个有效第一版。
2. **wr_cross_core_old**：第一版 + **seqlock 竞态修法**（2026-12-08 用户
   裁决"修一下新老两个版"同步应用）。第一版的"等一个读者 ack"池式部分
   隔离挡不住其余慢读者的写读重叠窗：0102 全核 8s 1933 行假 torn、0203
   机 117/126 核 3.81s 同源实证。修法 = kernel write_seqcount 范式（写者
   翻奇→dmb ish→5 槽 store→dmb ish→翻偶发布）+ 读者复核（dmb ishld
   load-load 栅栏后复核 epoch：变=合法重叠作废，不变=真撕裂 fail）。
   检测面不变（5×str/双×ldr asm 原样）。除此之外该件与第一版逐字节同。

## 3. 存档形态（按设计保留，**勿"修复"**）

| 形态 | 说明 |
|---|---|
| 无 fracture 钮 | auto-40 微段——yaml 带 `iterations` 字段**属预期**（第一版形态铁证；对照：0203_pattern 现役件无此字段） |
| 10 件 early-clobber 潜伏雷 | 863274aa 修前形态（A3+A25+B22） |
| 7 件链分布空转 | 82e45cbf..e42ce49e 修前形态（B1-B5+B2-1/B2-2，高核号 worker 零迭代仍计轮） |
| D1/D2/D4、E1/E3/E5 批末 memcmp | 即时化改造前语义 |
| rounds=0 守卫无 | 逐跳即时 triage 件无轮概念（原样） |

## 4. 逐件创建提交表（40 件）

| 族 | 件（_old） | 创建提交 |
|---|---|---|
| A | agu_lsl3_stream, agu_dual_index, agu_sxtw_index, agu_quad_parallel, agu_big_imm | 3bf9b222 |
| B | dep_chain_linear8, dep_chain_deep64, dep_chain_fork, dep_chain_ring, dep_chain_mixed_alu | bbdd2f39 |
| C | wr5_reload, wr8_reload, wr16_reload, wr_cross_core, wr_interleave_tight | 80aa6bd2 |
| D | rot_consume_wb1, rot_consume_wb3, rot_consume_wb_xaddr, rot_consume_wb_dual, rot_consume_wb_gpr | bbe16160 |
| E | rw_double_read, rw_bidir_postpre, rw_alu_interleave, rw_trirotate | 2f1b98f7 |
| E-例外 | rw_ldp_stp_1to1 | **2463f5d0** |
| A2 | agu_mrs_tls_base@412d087f, agu_mrs_chain@44ce47d0, agu_mrs_far_offset@9d3b9f0e, agu_mrs_cntvct@cc953428, agu_mrs_dual_base@cc953428 | 各自@ |
| B2 | dep_addr_synth@1a4bcc8b, _scaled@d59fb2d7, _carry@f9809a95, _dual@0af1f77e, _reverse@79de9053 | 各自@ |
| E2 | rw_l2_slide@dd90d818, _rnd@1f014e15, _pingpong@736863e7, _alu@69569d17, rw_l3_slide@0d39da44 | 各自@ |

头：agu_shared@3bf9b222 / dep_shared@bbdd2f39 / wr_shared@80aa6bd2 /
rot_shared@bbe16160 / rw_slide_shared@dd90d818（原名）。

## 5. 运行方法

```console
./builddir/sdcshield --quality=-1 -e <id>_old -t 5000 -n 1   # 单线程
./builddir/sdcshield --quality=-1 -e <id>_old -t 3600000     # 全核长窗
```

全 BETA——必带 `--quality=-1` 并核对 wall 时长（假绿陷阱）。`-t` 单位
毫秒。报文里的检测器名字保留第一版原名（非 _old）——属存档保真，以
`--list-tests` 的 `_old` id 为准。

## 6. 验证门（2026-12-08 落地时）

build 零告警（touch + reconfigure 后）；40 个 `_old` id 全在册；40/40
`-t 500 -n 1` 绿；yaml 带 `iterations` 字段（第一版形态）；wr_cross_core_old
注入翻位必红 + 全核长窗零误报（同 0203_pattern 修法验收口径）；0203_pattern
59 实例回归绿；zstd19 回归 pass；x86 非回归 by inspection（aarch64 guard）。
