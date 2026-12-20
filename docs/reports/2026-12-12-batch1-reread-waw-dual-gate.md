# 批 1（多读末次臂 + 判决字段 + 同址 WAW）双门验证报告

**日期**：2026-12-12 晚
**Spec**：0203 出规格（node72 会话，用户转交）第一批 5 件
**对象**：7 新 id + 4 原件增强（提交 16d7b1bb / dfa95ef1 / 85f393ca /
b0543150 / 6b4de222）
**机器**：0102（鲲鹏 920，192 核；病核 179）
**口径**：全核，`--quality=-1`（BETA），`-t 20000`（20 s/件，用户令）
**输出**：`/home/sdc/xupeng/campaign-20261211/`（yaml 双份）

## 交付清单

| 件 | 新 id | 核心判别面 | RED 臂实证 |
|---|---|---|---|
| 1.1 ldp_neon_flood | reread{2,3} | 同源 N 次 burst 夹洪流只验末次+首读影子（瞬态/持续一次回答）+CLEAN/DIRTY verdict+死装载校验 | INJ4=CLEAN+TRANSIENT / INJ6=DIRTY+PERSISTENT / INJ5=死装载 / INJ3=环 DIRTY |
| 1.2 cascade_tls_chase | reread | TLS 双读末次门（六 SIGSEGV 受害形状自复现）+stage-1 双 verdict | INJ6=CLEAN+TRANSIENT / INJ7=DIRTY / INJ8=stage-1 / 原 INJ1=双 verdict |
| 1.3 rot_consume_wb_waw | waw{,_d1,_d3} | 同址异值双存三档距离；WAW-REORDER/VALUE-CORRUPTION 归因（objdump：str q0,[x1];str q1,[x1] 同址异值背靠背；d3 八连 ldr q 洪流） | INJ1=REORDER / INJ2=CORRUPTION |
| 1.4 wr_shared 同槽档 | （wr5/8/16 一改三得） | env WR_WAW_SAME_SLOT=1 开（默认关=原形态连续性）；STALE-k 归位 | INJ1=STALE-k=0 / INJ2=CORRUPTION |
| 1.5 rw_flood_chase_waw | waw | 两同址对组间异值；CROSS-PAIR 交叉归因（mis-steer 面；objdump：str q0,[x23];str q0,[x23] 同基址双存） | INJ6=CROSS-PAIR |

4 原件增强（对照臂保留）：ldp_neon_flood（死装载+环读回 verdict）、
cascade_tls_chase（stage-1 双 verdict 冷路径）、wr 族（同槽档）、
rw_flood_chase/rot_consume_wb_dual（原件零改动纯对照）。

## 双门结果

- 可靠性（179 离线+timer 在岗）：7 新 id+mce_check 8/8 `exit: pass`
  零 fail（`reliability-b1new7-179off-20s.yaml`）。
- 有效性（179 上线 192 核）：8/8 `exit: pass` 零 fail
  （`validity-b1new7-179on-20s.yaml`）——191 健康核零红（假阳性面
  干净）；179 本窗零发作=诚实负结果（抓错力由 RED 全臂证明）。
  跑毕立即还原（179 离线+timer active 已核对）。

## 开发实录三病（RED 臂当场抓出，同谱系）

1. deferred 门基准用 live src[]——污染源自洽漏检（ldp INJ6，
   gpr_multi_str v2 同病）；修=金身快照。
2. INJ7 毒在 read#1 前被 stage-1 先咬——位置改链后专打 read#2 门。
3. INJ6 改 vb 后 shadow 同步跟随=自洽（rw）；修=单边注入
   （存 va、shadow 留 vb）。

## objdump 关键铁证

- d0 WAW：`str q0,[x1]; str q1,[x1]`（同址异值背靠背）+`ldr q0,[x1]` 读回。
- d3 WAW：8 连 `ldr q0,[x1]` 洪流夹两同址 str。
- rw_waw：`str q0,[x23]; str q0,[x23]` 与 `str q0,[x0]; str q0,[x0]`
  同基址双存对。
- ldp reread2：50 组独立 ldp q,q（N 组无 CSE）。

## 计数链

0203_pattern 77→82 文件、86→93 实例；+7 全 BETA（PROD 641 不变）
→ 0102 实测 **641 PROD / 1078 q0 / 1082 q-1**（三级 --list-tests
与链账一致）。

## 交 node72 判读提示（预注册阶梯）

- reread 件红、同窗原件绿 → 多读臂独有显形：报文 verdict 字段直出
  （CLEAN+首读净+末次错=瞬态在途三重证据；DIRTY=存储路）。
- 同址 WAW 红、不同址绿 → store buffer 保序坐实。
- wr 同槽档战役层显式 WR_WAW_SAME_SLOT=1（判读独立于原形态）。
