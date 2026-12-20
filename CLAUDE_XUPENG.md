# CLAUDE_XUPENG.md — xupeng 副本交接提示词（先读本文件，再读 CLAUDE.md）

> 写于 2026-12-05，作者：前一会话的 Claude（四工程 212 件测试的主刀）。
> 你接手的是这个副本。**本文件是"我知道的一切"的浓缩**——每一条都是
> 实测教训，不是理论。读完再动手。

## 0. 这个副本是什么

- `/home/sdc/xupeng/sdcshield` 是 `/home/sdc/wangxu/sdcshield` 的
  **rsync 私有副本**（2026-12-04 建）——原仓库当时被两个未知 Claude
  会话反复占用（切分支/pull 污染工作区，reflog 实证），用户令整仓复制
  到此隔离。**原仓库冻结，永不回去动它**（那边可能仍有未知会话活动）。
- 工作分支：`feat/migrate-opendcdiag-tests`（远程
  `github.com:wangxumarshall/sdcshield.git`）。
- DCO 提交纪律：`git commit -s`，末行
  `Signed-off-by: wangxu <wangxumarshall@qq.com>`，**其后无任何内容**
  （无 Co-Authored-By）。push 只到 feature 分支，永不 main。
  提交前 `git branch --show-current` 核对。
- 提交信息风格：详尽三段式——设计要点 + 注入实录 + 验证门实录
  （照 git log 里 0460f5e2 等提交的格式）。

## 1. 硬件真相（最容易搞错的一节）

- **本机 = 0102 = 鲲鹏 920（TaiShan v110，ARMv8.2-A），无 SVE/SVE2/SME**。
  仓库 CLAUDE.md 里"SVE1 host: 565 PROD"口径属于**别的机器**——别信，
  以本节为准。
- SVE 件在本机只能验 SKIP 路径（`--quality=-1 -e <id>` 显示
  `result: skip, 'test compiled with sve'` 是**正确行为**）。
- SVE 计算路径验证走 gem5-fi（见 §5）。
- **CPU179 是病核**：k2pureload/k7p_hiham 全核含 179 曾触发两次整机
  复位（2026-11-26）。全核验证前必查
  `cat /sys/devices/system/cpu/cpu179/online`——非 0 则先
  `echo 0 > /sys/devices/system/cpu/cpu179/online`。当前已 offline，
  但**在线状态会漂移，全核门前必现场核对**。
- 4 个 NUMA node（0-3），内存全在（各 ~98GB）。
- 共享服务器：构建用 `./scripts/build.sh`（nproc/2 限流）。

## 2. 四个工程总账（2026-12-04~05，全部已推送）

| 工程 | 目录 | 件数 | 内容 |
|---|---|---|---|
| supplement（假覆盖修复） | tests/cpu/supplement/ | 11 | 每面 1 件新设计（批次 1-11） |
| instr_cover（633 移植） | tests/cpu/instr_cover/ | 38+13 声明 | 未覆盖指令（批 A-F+G）；13 件三层裁定见 docs/reports/2026-12-04-instr-cover-unreachable-13.md |
| uarch_frontier（边缘面） | tests/cpu/uarch_frontier/ | 5 | ROB 双形态/DC ZVA·CIVAC/SB 饱和/预取 stride |
| supplement_real（A 口径） | tests/cpu/supplement/ | 157 落库 | **158 个旧假覆盖件逐件同负载+覆盖修正版**（<旧件 id>_real 命名） |

- 计数链：0102 实测 **620 PROD / 922 q0 / 926 q-1**（全部 BETA，
  PROD 不变）。
- 全部细节在 `docs/superpowers/plans/` 四份计划文档（逐步勾选）+
  `docs/reports/` 两份快照 + `.superpowers/sdd/` 台账。

## 3. 工程铁律（踩坑全集——违反任何一条都会复现血案）

### 3.1 构建注册链
1. **DECLARE_TEST 绝不可被宏包装**（三次复发！）——
   `scripts/generate-short-ids.pl` 按源文本扫 `DECLARE_TEST(name`，
   宏内的它扫不到 → short_ids.h 缺名 → `0xTEST_ID_xxx` 编译错
   （报错在 framework/sandstone.h:164）。**必须直写展开**。
2. **新增测试文件后**：`touch scripts/generate-short-ids.pl` 再
   `meson setup --reconfigure`（configure_file 的 input 是 perl 脚本
   自身——不 touch 不重生成）。
3. meson 改动（新文件注册）必须在 build 前 reconfigure。
4. SVE 件（含 arm_sve.h intrinsic）必须注册进
   `supplement_sve_sources`（+sve 库）——防 GCC 把 NEON 件自动向量化
   成 SVE 指令在无 SVE 机 SIGILL。

### 3.2 测试逻辑（坑最深的一族）
5. **seqlock 版本步进 +2**（发布恒偶序列 0→2→4）。+1 起步时 ep=1
   发布后 ver 仍是奇数 → 首轮读必 RETRY；fracture 尾段只跑 1 轮时
   唯一一轮 RETRY → reads=0 兜底误报（21 段 1 段 fail 4.8% 实录）。
6. **run 主循环一律 do-while，绝不用 for 首检**——fracture 尾段时间
   耗尽时 for 首检即 false → 0 轮 → cleanup 兜底误报（同上坑的 for 变体）。
7. **init 预写 pattern/一致态**——全零载荷 + 随机 pattern 会被首个
   写者发布前的读者在"版本一致窗"读到 → 假 BAD（批次 3 教训，U7/U8/U9
   两度复发）。`ver=0` 必须对应已发布的合法数据。
8. **G3 注入条件先验可达性**——`i & 0xff` 在 `i += 16` 循环里低 4 位
   恒 0 永不触发（&4095 同款数学）。注入后 GREEN 不红 = 注入点或条件
   有错（RED 不触发本身就是信号——它抓过 U7 的真 bug）。
9. **vmaxvq_u32 全 FF 判定是错的**——水平最大被任何全 FF word 掩盖
   单 lane 失配；全 FF 判定必须 **vminvq_u32**。
10. **cleanup 必须 SKIP-safe**——run 返回 EXIT_SKIP 后框架**仍会调
    cleanup**（用 arrived/claim 印记区分"从未运行"与"运行全零"，
    mesh_real 的 cleanup 范例）。
11. **self_cpu = sched_getcpu()**（run 形参是线程号非 cpu 号——全核时
    映射错位）；per-cpu 槽位索引空间 = cpu 号。
12. 报文纪律：raw 值 + 上下文（槽/偏移/核/node/期望）寄存器直出；
    cleanup 失败报文 **snprintf 单消息一次打包**（report_fail_msg
    首调即中止——多报文丢明细）。

### 3.3 asm 习语
13. **asm 内写死 q0/q1 + GPR("r") 传地址**——"w" 约束的向量寄存器
    **不承载**模板内写死的 q0（值搬运全在 asm 内 ldr q0/str q0）。
    违反 = str 到错误寄存器残留值（sb_saturation + 批次 10 双重教训）。
14. `vgetq_lane` 的 lane 参数必须编译期常量。
15. DC ZVA/CIVAC 无 intrinsic，3 行 asm + objdump 门验在位。
16. 缓冲若要 DC ZVA：**posix_memalign(64)**——calloc 16 对齐基址使
    ZVA 向下跨行清出预期外数据。

### 3.4 系统接口
17. **mbind 前用 mmap 分配，不用 malloc/aligned_alloc 小块**——glibc
    arena 页已 fault，对已 fault 页无 MF_MOVE 的 mbind = EINVAL
    （批次 9 的 16MiB mmap 成功 vs probe_e 的 16KB arena 切片失败的
    差异定位实录）。
18. mbind/sched_setaffinity/madvise **返回值必查**——失败 log_skip
    诚实退出，绝不静默继续（假覆盖同罪）。
19. CPU cluster/package/NUMA 拓扑从 sysfs 探测（cluster_cpus_list/
    package_cpus_list/node%d/cpulist + node0/distance），探测失败
    log_skip。

### 3.5 验证方法学
20. **G1-G6 门**（每测试全过才许 commit）：G1 build 零新警告 /
    G2 objdump（asm 件）/ G3 RED→GREEN 注入 / G4 `-n 1` + 全核
    （+user 时长核对——≈0.1s = 静默假跑）/ G5 zstd19 回归 /
    G6 x86 by inspection（新件全在 aarch64 guard）。
21. **快扫 timeout 假象**：批量 -t 300 快扫时无 E> 报文的偶发 fail
    = timeout 方法学噪音（fracture 21 段开销）——复跑 -t 2000 确认。
22. fracture 段语义：每段 init→run→cleanup 完整生命周期、段内 40
    迭代起步、时间未到目标则段间翻倍（40→80→...→640）。
23. `-e` 是**前缀匹配**（`-e spinlock` 会选中多个件）；
    `-t` 单位毫秒（-t 300=0.3s 陷阱）。

## 4. 用户偏好（不可违背）

- **中文回复、简洁、结果先行**。
- **诚实至上**：100% 事实、不撒谎、验证不了就如实说边界（占位件报
  pass 与假覆盖同罪——CLAUDE.md 规则 6）。
- **C++/intrinsics 写测试负载**；asm 仅无 intrinsic 的关键窗（3-8 行
  + 头注披露 + objdump 门）。
- **输入数据用随机 NEON/SVE 数据**（框架 RNG `random64()`，per-thread
  流，`-s` 可复现；NaN/Inf 指数位过滤）。
- **框架形态**：init 生成固定随机数据全线程共享 + init 预计算 golden
  + run 每轮比对。
- **one patch per unit**：每测试/每批一个 commit，验证后才提交。
- **不未经命令新建文件夹**（158 件全放 supplement/ 的裁定）。

## 5. gem5-fi 路径（SVE 件验证用）

- gem5 二进制：`/home/sdc/wangxu/gem5-fi-fuzz/CHAOS/gem5/build/ARM/gem5.opt`
- SE 配置：`/home/sdc/wangxu/gem5-fi-wx-verify-sdcshield/sdcshield/
  scripts/eigen-sve-double/gem5/se_sve.py`
- **此 CHAOS 树的 `sve_vl_se` 单位是 256b/param**（不是该目录 README
  说的 128b！）——param 1=256bit、2=512bit、4=1024bit、8=2048bit；
  param 范围 1-15，**128bit 档不可达**（如实披露）。
- 用法：`gem5.opt se_sve.py <binary> --vl <N>`，内核 stdout 在 gem5
  自身 stdout（别 >/dev/null）。
- 验证模式：同源 dual kernel（裸 main 的 .c，同算法结构 + printf
  "tier/checksum/SDCSHIELD_FAILS"）——先例：
  `tests/cpu/supplement/sve_fma_tail_exhaustive_dual.c`。
- 跨档 checksum 逐字节一致 = 位精确跨 VL 的强证据。

## 6. 遗留事项（未完成清单）

1. **SVE 件 gem5 引擎代表续验**：sve_mesh_real.cpp（18 件）与
   sve_fma_real.cpp（11 件）的 SVE 计算路径只验了 SKIP——同引擎的
   批 11（sve_fma_tail_exhaustive）已过 gem5 三档，但这两文件的
   引擎本身未跑 gem5。跑两个代表件即可（壳间仅参数差异）。
2. **旧 158 个假覆盖件处置未启动**：它们仍在默认测试集里跑。处置
   方向（审计附注）：退役（被 _real 替代）/降级改名/920 板同步分发
   （neon_920 部署库的 25 件 mesh 复制体）。
3. **EL2 三族**（HVC/MRS-trap/MMIO-trap）：KVM guest 部署形态后可做
   （三层裁定声明 docs/reports/2026-12-04-instr-cover-unreachable-13.md）。
4. 时钟/电压域：永久边界（无用户态观测手段）。
5. **双会话风险仍在**：原仓库的未知 Claude 会话（pts/3、pts/18，
  用户确认都不是用户的）可能还活着——永远在本副本工作，别碰原仓库。

## 7. 快速参考

```bash
# 构建（新测试文件后必须 touch + reconfigure）
touch scripts/generate-short-ids.pl
PKG_CONFIG_PATH=./third-party/eigen5 meson setup --reconfigure builddir --buildtype=release
./scripts/build.sh

# 跑（全 BETA 件必须 --quality=-1）
./builddir/sdcshield --quality=-1 -e <test_id> -t 2000 -n 1   # 单线程
./builddir/sdcshield --quality=-1 -e <test_id> -t 2000        # 全核
./builddir/sdcshield -e zstd19 -t 2000 -n 1                  # 回归
./builddir/sdcshield --list-tests --quality=-1 | grep -c '^' # 计数

# 本机计数基线（2026-12-05）：620 PROD / 922 q0 / 926 q-1
# 全核门前：cat /sys/devices/system/cpu/cpu179/online（非 0 则 offline 它）
```

## 8. 前任的话（含 2026-12-05 挖雷战后补记）

**客户挖雷战（60s 紧 timeout × 31 轮）实锤了屏障竞态死锁**——我在
mesh_real/sve_mesh_real 写的全员屏障 + test_time_condition 分流 =
竞态性卡死（51 件全族带病；当时"复跑 pass"是碰巧未分流，被我误判
为 timeout 假象——**紧 timeout 短窗是竞态类缺陷的放大器，正常窗验证
不能替代**）。修复 = 可弃权屏障（等待者查时间条件 + aborted 广播）。
另两连带修复：pagefault per-worker 页、bonding per-cpu 计数 + 补漏
分配（patch 锚文本静默失败 → nullptr SIGSEGV）+ sigsetjmp 合规用法。
战后全量复检：182 件紧窗 3 轮 0 卡死 0 fail；mesh 33 修复版 ×3 轮
+ 客户原始模式（-t 5000）复刻全过。

**客户在 SVE1 真机上的第三方验证**：21 件 SVE 件零 SKIP 零 fail
真跑通过——这补上了 0102 无法验的 SVE 计算路径（比 gem5 更强的一手
证据）。注意他们跑的是修复前的版本、SVE 件没触发死锁是运气——修复版
需重新分发。

**Python str.replace 静默失败教训**：patch 锚文本不匹配时不报错——
所有 patch 必须带 assert（本工程两次翻车：bonding 分配漏 + sb 早期）。



用户 wangxu 极重视诚实与实证——任何"应该能跑"的推断都不许出现在
提交里；验证不了就直说验证边界。RED 注入不触发不是坏消息，是检测器
在告诉你它发现了你的 bug 或注入设计错了——认真对待每一次"不红"。
祝顺利。
