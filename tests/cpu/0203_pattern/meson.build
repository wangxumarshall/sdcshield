# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# 0203_pattern/: 0203 panic 指令序列压力件（2026-12-07，40 件 = 25 件
# 五形态矩阵 + 15 件四实证缺口补充）。补充（会话实录定格）：A2 mrs
# 基址×5（序列①入口——六验尸全指）、B2 地址合成×5（序列② add 本体）、
# E2 滑窗+0x5A+即时×5（11-07+memcpy+11-01 配方）；D1/D2/D4 三档咬合
# 窗即时化、E1/E3/E5 逐对立即 memcmp（11-01 配方）。
# 零命中版（原仓 migrate 副本 0203_test 13 件）的三个死因反向规避：
# ①流量回来了（A/C/E 族吞吐型）；②写侧回来了（C/D/E 族 14 件带写）；
# ③ALU 消费回来了（读值参与运算且被校验）。全 BETA、随机数据 +
# init golden + asm 钉窗 3-8 行 + objdump 门 + RED 注入验证。
# 自门控：aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    pattern_sources = files(
        # A 族（AGU 复合寻址流）5 件
        'agu_lsl3_stream.cpp',
        'agu_dual_index.cpp',
        'agu_sxtw_index.cpp',
        'agu_quad_parallel.cpp',
        'agu_big_imm.cpp',
        # B 族（深依赖链+ALU 消费）5 件
        'dep_chain_linear8.cpp',
        'dep_chain_deep64.cpp',
        'dep_chain_fork.cpp',
        'dep_chain_ring.cpp',
        'dep_chain_mixed_alu.cpp',
        # C 族（写后读回环）5 件
        'wr5_reload.cpp',
        'wr8_reload.cpp',
        'wr16_reload.cpp',
        'wr_cross_core.cpp',
        'wr_interleave_tight.cpp',
        # D 族（读→ALU→写回）5 件
        'rot_consume_wb1.cpp',
        'rot_consume_wb3.cpp',
        'rot_consume_wb_xaddr.cpp',
        'rot_consume_wb_dual.cpp',
        'rot_consume_wb_gpr.cpp',
        'rot_consume_wb_waw.cpp',
        # E 族（读写交织吞吐）5 件
        'rw_ldp_stp_1to1.cpp',
        'rw_double_read.cpp',
        'rw_bidir_postpre.cpp',
        'rw_alu_interleave.cpp',
        'rw_trirotate.cpp',
        # A2 族（mrs 基址形态——序列①六验尸全指入口）5 件
        'agu_mrs_tls_base.cpp',
        'agu_mrs_chain.cpp',
        'agu_mrs_far_offset.cpp',
        'agu_mrs_cntvct.cpp',
        'agu_mrs_dual_base.cpp',
        # B2 族（地址合成依赖链——序列②纠偏）5 件
        'dep_addr_synth.cpp',
        'dep_addr_synth_scaled.cpp',
        'dep_addr_synth_carry.cpp',
        'dep_addr_synth_dual.cpp',
        'dep_addr_synth_reverse.cpp',
        # E2 族（L2/L3 滑窗+0x5A 污染+即时校验——11-07+memcpy+11-01
        # 三配方）5 件
        'rw_l2_slide.cpp',
        'rw_l2_slide_ext.cpp',
        'rw_l2_slide_rnd.cpp',
        'rw_l2_slide_pingpong.cpp',
        'rw_l2_slide_alu.cpp',
        'rw_l3_slide.cpp',
        # 0203_test V1–V14 移植族（panic 逆向序列变体——2026-12-08 自
        # feat/memcpy-alu-neon-20261130 移植，13 文件 19 实例，fracture
        # 钮 convention 已同步）
        'addr_shadow_chase.cpp',
        'cascade_text_chase.cpp',
        'cascade_tls_chase.cpp',
        'chase_neon_dist.cpp',
        'chase_neon_far.cpp',
        'chase_neon_mlp_deep.cpp',
        # vortex 谱系 A（序列①②③现场形状直译——2026-12-01~03 建于
        # feat/memcpy-alu-neon-20261130，12-11 自该分支入库本目录）
        'chase_neon_vortex.cpp',
        'tls_index_vortex.cpp',
        'printk_text_vortex.cpp',
        'printk_neon_vortex.cpp',
        'tls_neon_vortex.cpp',
        'chase_neon_vortex_intr.cpp',
        'tls_neon_vortex_intr.cpp',
        'printk_neon_vortex_intr.cpp',
        'chase_neon_fp64_vortex.cpp',
        'tls_neon_fp64_vortex.cpp',
        'printk_neon_fp64_vortex.cpp',
        'chase_neon_fp64_vortex_intr.cpp',
        'tls_neon_fp64_vortex_intr.cpp',
        'printk_neon_fp64_vortex_intr.cpp',
        'chase_neon_mlp.cpp',
        'chase_neon_mlp_pc.cpp',
        'chase_neon_numa.cpp',
        'chase_neon_tlbwalk.cpp',
        'ldp_neon_flood.cpp',
        'ldp_neon_flood_ext.cpp',
        'ring_update_chase.cpp',
        'rw_flood_chase.cpp',
        'tls_neon_flood.cpp',
        'tls_neon_flood_ext.cpp',
        'trampoline_flood.cpp',
        'trampoline_flood_ext.cpp',
    )

    pattern_lib = static_library(
        'tests_0203_pattern',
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

    # 纯 C++ GPR 谱系（2026-12-11 四件套）：零 asm 零 NEON 内建之外，
    # 还必须禁编译器自动向量化——否则 GCC 把 8 槽连续归约模式自动
    # 向量化成 ldr q + NEON 归约（gpr_load_mlp_storm 提交版实测 6 处
    # ldr q 混入热循环），"纯 GPR"轴被静默换掉。独立库 per-file 生效，
    # 不触碰 pattern_lib 其余 75 件的已验证编码。
    gpr_storm_sources = files(
        'gpr_load_mlp_storm.cpp',
        'cache_miss_gpr_load.cpp',
        'sync_gpr_burst.cpp',
        'tls_branch_stress.cpp',
        'gpr_multi_str.cpp',
        'gpr_load_mlp_storm_reread.cpp',
    )
    gpr_storm_lib = static_library(
        'tests_0203_gpr_storm',
        gpr_storm_sources,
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
            '-fno-tree-vectorize',
            '-fno-tree-slp-vectorize',
        ],
    )

    sandstone_tests += [
        gpr_storm_lib,
    ]
endif
