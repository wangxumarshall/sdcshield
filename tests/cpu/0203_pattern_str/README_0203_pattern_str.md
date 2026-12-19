# 0203_pattern_str — 0203 写侧多 str 谱系（2026-12-13 目录化）

用户 2026-12-13 指令：将 0203 机器多次 str 检测件自 0203_pattern
独立成目录。**纯迁移零增减**（git mv 保史；id/验证链/计数链全不变
——迁移后三级 --list-tests 641/1083/1087 与迁移前逐位一致）。

## 谱系清单（7 文件 10 id + 2 共享头）

| 件 | id | 形态 | 验证门 commit |
|---|---|---|---|
| gpr_multi_str.cpp | gpr_multi_str{2,3} | 同值 N 路 str+装载风暴+延迟终值四归因链（SINGLE-STR/LOST-WRITE/PRE-STORE-BAD/DETECTOR-GHOST） | 482f4b47 |
| rot_consume_wb_waw.cpp | rot_consume_wb_waw{,_d1,_d3} | 同址异值双存三档距离（WAW-REORDER/VALUE-CORRUPTION 归因） | 85f393ca |
| rw_flood_chase.cpp | rw_flood_chase{,_waw} | K8 在飞×四连写洪流；waw=两同址对组间异值（CROSS-PAIR 归因） | 6b4de222 |
| wr{5,8,16}_reload.cpp | wr{5,8,16}_reload | 五/八/十六连写→读回环（序列③公告栏链）；env WR_WAW_SAME_SLOT=1 开同槽 WAW 档（STALE-k 归位） | b0543150 |
| wr_shared.h / rot_shared.h | — | C 族/D 族共享底盘（同迁；0203_pattern 残留件经 ../0203_pattern_str/ 相对路径引用） | — |

对照臂（不同址/共享底盘，留 0203_pattern 判读连续）：rot_consume_wb_dual、
chase_neon_mlp_k{2,4,8}（共享表）。L2_cache 写侧三探针恒等族
（waw2str/dstr4/strfwd_l2 三档）属 L2 驻留谱系不在本目录。

全 BETA（--quality=-1 在册）；aarch64 guard，x86-64 untouched。
迁移验证：构建零新警告、10 id 在册、迁移族+依赖件（wr_cross_core/
rot_consume_wb_dual 等 7 件经相对路径引用共享头）20s 全绿、
wr 同槽 env 档绿、zstd19 pass、全核抽查绿。
