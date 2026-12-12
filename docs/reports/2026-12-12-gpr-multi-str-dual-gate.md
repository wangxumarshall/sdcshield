# gpr_multi_str 双实例双门验证报告（可靠性 + 有效性）

**日期**：2026-12-12
**对象**：`tests/cpu/0203_pattern/gpr_multi_str.cpp` 两实例
（gpr_multi_str2 / gpr_multi_str3，提交 482f4b47，纯 C++ 谱系 5 写侧补位）
**机器**：0102（鲲鹏 920，192 核；病核 179）
**口径**：全核，`--quality=-1`（BETA），`-t 20000`（20 s/件，用户令）
**输出**：`/home/sdc/xupeng/campaign-20261211/`（yaml 双份）

## 设计依据（用户盲点指令直译）

neon 族命中发生于多次 str 期间（hit1 嫌疑窗=背靠背双存
str q(temp)→str q(dst)；CPU179 store 数据寄存器独立谱系先例）。
纯 C++ 谱系此前 4/4 读侧，写半边空档——本件补位：读源→0x5A 污染
→同值 N 路独立 str（地址各异防 CSE）→8 槽装载风暴（延迟本体）→
风暴后读回全部 N 路终值逐路对**金身快照**比对（基准=金身而非写时
值——写前已坏对写时值自洽，漏检）。

## 四归因链（现有件无覆盖的判别面）

| 归因 | 判据 | RED 臂实证 |
|---|---|---|
| SINGLE-STR | 仅 1/N 路错 | ARM1 首路 ^1 → fail+精确归因 |
| LOST-WRITE | 0x5A 残留 | ARM2 置毒 → fail+0x5A 可见 |
| PRE-STORE-BAD | N 路同值全错+源净 | ARM3 源 ^bit60 → fail+归因 |
| DETECTOR-GHOST | 复读全对 | ARM4 影子 ^1 → fail+归因 |

报文四组字段：want / src-read / paths-now / shadow 首读。

## objdump 门（N=2 run）

`ldr x6,[x23,x0,lsl#3]` → `str x6,[x21,x28]` + `str x6,[x21,x2,lsl#3]`
——同一寄存器背靠背双存两地址（hit1 形状 GPR 直译）；零 NEON q。

## 开发实录两检测器缺陷（RED 臂当场抓出）

1. v1 deferred 只验末路——首/中路错全漏检；修=全 N 路读回比对。
2. v2 比较基准用写时缓存值——写前已坏自洽漏检；修=基准=金身快照。

## 双门结果

- 可靠性（179 离线+timer 在岗）：2 实例+mce_check 3/3 `exit: pass`
  零 fail（`reliability-gms2-179off-20s.yaml`）。
- 有效性（179 上线 192 核）：3/3 `exit: pass` 零 fail
  （`validity-gms2-179on-20s.yaml`）——191 健康核零红（假阳性面
  干净）；179 本窗零发作=诚实负结果（间歇故障，抓错力由 RED 四臂
  证明）。跑毕立即还原（179 离线+timer active 已核对）。

## 计数链

0203_pattern 76→77 文件、84→86 实例；+2 全 BETA（PROD 641 不变）
→ 0102 实测 **641 PROD / 1071 q0 / 1075 q-1**（三级 --list-tests
口径与链账一致）。
