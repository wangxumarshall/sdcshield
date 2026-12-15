# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0.
#
# 0103_pattern/: 0103 CPU27 HPCG 序列压力件（2026-12-15，四件起步）。
# 依据：0103 板 CPU27 三连同核 L1D deferred error（09-27/10-06/11-23，
# 11-23 SIGBUS 杀死 xhpcg 于 CG 开跑 24 秒，docs/reports/
# 2026-12-15-0103-cpu27-l1d-hpcg-sigbus-pm.md）。检测面 = CPU27 画像：
# L1D 驻留读写对流 + gather 链 load-hit + FMA 消费 + SymGS RAW 链。
# 全 C++/intrinsics 主体（用户 2026-11-27 指令），house pin asm 仅
# 单条 gather ldr（与 0203_pattern 同款）。全 BETA、随机数据 +
# 写入时金身快照 + 零轮守卫 + init 金身自检 + INJ1-2 编译期注入臂
# （meson 零定义零残留）。自门控：aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    pattern_sources = files(
        # HPCG SpMV gather 链直译（A 族——值装载 gather+FMA 消费）
        'hpcg_gather_fma.cpp',
        # HPCG SymGS 前向替代 RAW 链（B 族——镜像金身+截断精确域）
        'hpcg_symgs_chain.cpp',
        # L1D 驻留读写对流（C 族——CPU27 故障级 RMW 风暴）
        'l1d_rw_resident.cpp',
        # FP64 FMA 累加风暴（D 族——值面静默注入检测）
        'fma64_accum_storm.cpp',
        # 激发压力二批（2026-12-15 晚，0103 增量情报落地）：
        # L1D fill 路径风暴+签名窗扫掠 / SpMV L2 fill gather 双次序
        'l1d_fill_sig_sweep.cpp',
        'hpcg_gather_l2fill.cpp',
        # 激发压力三批（2026-12-16，wave-3 四轴）：
        # B2 跨核失效→回填（locv_b2 113ms 谱系）/ MLP K 阶梯 /
        # 脏回写密度 / L1D 内体三轴（组饱和+反LRU+爆发排干）
        'l1d_b2_pair_inval.cpp',
        'hpcg_gather_mlp.cpp',
        'l1d_dirty_evict_storm.cpp',
        'l1d_set_thrash_assoc.cpp',
    )

    pattern_lib = static_library(
        'tests_0103_pattern',
        pattern_sources,
        build_by_default: false,
        include_directories: [
            framework_incdir,
        ],
        dependencies: [
            boost_dep,
        ],
        cpp_args: [
            debug_c_flags,
            default_cpp_warn,
            default_cpp_flags,
            march_generic_flags,
            '-march=armv8.1-a',
        ],
    )

    sandstone_tests += [
        pattern_lib,
    ]
endif
