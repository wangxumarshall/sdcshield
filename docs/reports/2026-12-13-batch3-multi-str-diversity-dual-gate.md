# 批 3（多次 str 多样性 11 id）双门验证报告

**日期**：2026-12-13
**Spec**：0203 第三批 §3.1–3.8（8 件清单 11 id，落位 0203_pattern_str/）
**提交**：c4d8d642（11 id）+ 2724de07（三缺陷修复）
**机器**：0102（鲲鹏 920，192 核；病核 179）
**口径**：全核，`--quality=-1`（BETA），`-t 20000`（20 s/件）
**输出**：`/home/sdc/xupeng/campaign-20261211/`（yaml v4/有效性两份）

## 交付清单（母体 gpr_multi_str 逐件换一轴）

| id（§） | 换的轴 | objdump 门 |
|---|---|---|
| printk_text_vortex_multi_str{5,2}（3.5 最高优先） | 序列③五连写公告栏 N=5 直译+N=2 对照（ldp x9,x10/ldp x11,x12/ldr x13 asm 逐字照抄） | x9–x13 形×6 |
| multi_str_storm_interleave（3.1） | 异值异址×dstr4 写洪流间隔（≥256KB） | 写洪流 11 str |
| multi_str_stp_pair（3.2） | stp q,q 对存 256-bit（序列③写侧原形，全 pattern 零覆盖） | stp q,q×5（修复后 32B 不相交对） |
| multi_str_defer_long（3.3） | 跨 64 轮驻留延迟验（报文带 write→verify 距离） | — |
| multi_str_subword_{b,h,w}（3.4） | strb/strh/str w 窄存三档（金身按窄宽展开） | strb+strh×11 |
| tls_str_flood（3.6） | tpidr 路线写侧（双面验证带 face 归因） | mrs tpidr×1 |
| rw_l2_slide_multi（3.7） | L2 滑窗+16 轮滑出驻留域延迟验 | — |
| wr_interleave_multi（3.8） | C5 最紧交织×多路叠加 | — |

共同底盘 multi_str_shared.h：四归因链+金身快照基准+0x5A 污染+影子
首读+seed 报文+512KB 间隔洪流（≥256KB §3.x 硬性条款）。

## 双门结果

- 可靠性（179 离线+timer 在岗）：11 id+mce_check **12/12 exit:pass 零红**
  （`reliability-b3new11-179off-20s-v4.yaml`）。
- 有效性（179 上线 192 核）：**12/12 exit:pass 零红**
  （`validity-b3new11-179on-20s.yaml`）——191 健康核零红+179 本窗零
  发作=诚实负结果（批 2 reread3 已证 179 对 GPR 风暴×多读形态高敏，
  本批为写侧形态面）。跑毕立即还原（179 离线+timer active 核对）。

## 开发实录：可靠性门三连红的根治（诚实账，提交版三缺陷全为设计错）

| 轮 | fail 数 | 根因 | 修法 |
|---|---|---|---|
| v1/v2 | 19/11 | stp 对存 16B 步距×32B 写=相邻对重叠+组界越界 64B 砸堆（gdb 帧 #14+报文 z/base 实证） | 32B 不相交步距+group_elems 16 |
| v3 | 479（GHOST 签名） | 共享 arena 跨 worker 伪影（want==复读+首读异值+邻核 tag+纯 C++ A/B 复现——asm 无辜） | per-worker 私有 vector（批 2 pc 先例） |
| — | — | group 索引 *7919 混 self 仍有对撞 δ | round%1024 组进位 |

另两早期缺陷（已在前 commit）：zone 步距漏乘 group_elems（堆腐坏
free(): invalid next size）；printk 环漏 +8 slack（掩码环边界五连写
越界 32B）。

**指纹教训入库**：共享 arena 伪影会伪装成硬件 GHOST 签名（复读全对
仅首读错+邻核 tag）——与真硬件 TRANSIENT 的区分须靠 -n1 对照+纯
C++ A/B 双证；32B 房钉对存的步距必须按字节宽不交叉计算。

## RED 臂实证（检测器自证不瞎）

INJ9=SINGLE-STR+seed / INJ10=LOST-WRITE（v2 volatile 后置毒——
迭代守卫式注入被分支融合吃掉的实录）/ INJ11=subword 宽度标注
SINGLE-STR / INJ12=64 轮驻留距离字段直出。

## 计数链

0203_pattern_str 8→11 文件、10→21 id；+11 全 BETA（PROD 641 不变）
→ 0102 实测 **641 PROD / 1094 q0 / 1098 q-1**。
