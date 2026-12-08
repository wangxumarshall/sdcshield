# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# 0203_old/: 0203_pattern 40 件第一版存档套件（2026-12-08 用户裁决：
# 第一版有效，原样保留）。提取 = 各文件创建提交原样（git diff-filter=A
# 机械派生），除 DECLARE_TEST id 与文件名加 _old 后缀外逐字节等于第一版
# （脚本 diff 断言门逐件核过）。两例外：
#   ① rw_ldp_stp_1to1_old 取 2463f5d0——创建提交 2f1b98f7 误带 G3 注入
#      残留（rounds==5 && i==0 dst[0]^=1），14:47 清理版为首个有效第一版；
#   ② wr_cross_core_old = 第一版 + seqlock 竞态修法（用户裁决同步修两版：
#      原"等一个读者 ack"挡不住慢读者写读重叠——0102 全核 8s 1933 行假
#      torn 实证；修法 = kernel write_seqcount 范式 + 读者复核 load-load
#      栅栏，检测面 5×str/双×ldr asm 不变）。
# 存档形态（按设计保留，勿"修复"）：无 fracture 钮（auto-40 微段——yaml
# 带 iterations 字段属预期形态铁证）、10 件 early-clobber 潜伏雷（863274aa
# 修前）、7 件链分布空转（82e45cbf 修前）、D1/D2/D4 与 E1/E3/E5 批末
# memcmp 语义（即时化改造前）。全 BETA：运行必带 --quality=-1 并核对
# wall 时长（BETA 假绿陷阱）。自门控：aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    old_sources = files(
        # A 族（AGU 复合寻址流）5 件 @3bf9b222
        'agu_lsl3_stream_old.cpp',
        'agu_dual_index_old.cpp',
        'agu_sxtw_index_old.cpp',
        'agu_quad_parallel_old.cpp',
        'agu_big_imm_old.cpp',
        # B 族（深依赖链+ALU 消费）5 件 @bbdd2f39
        'dep_chain_linear8_old.cpp',
        'dep_chain_deep64_old.cpp',
        'dep_chain_fork_old.cpp',
        'dep_chain_ring_old.cpp',
        'dep_chain_mixed_alu_old.cpp',
        # C 族（写后读回环）5 件 @80aa6bd2
        'wr5_reload_old.cpp',
        'wr8_reload_old.cpp',
        'wr16_reload_old.cpp',
        'wr_cross_core_old.cpp',
        'wr_interleave_tight_old.cpp',
        # D 族（读→ALU→写回）5 件 @bbe16160
        'rot_consume_wb1_old.cpp',
        'rot_consume_wb3_old.cpp',
        'rot_consume_wb_xaddr_old.cpp',
        'rot_consume_wb_dual_old.cpp',
        'rot_consume_wb_gpr_old.cpp',
        # E 族（读写交织吞吐）5 件 @2f1b98f7（E1 例外取 2463f5d0）
        'rw_ldp_stp_1to1_old.cpp',
        'rw_double_read_old.cpp',
        'rw_bidir_postpre_old.cpp',
        'rw_alu_interleave_old.cpp',
        'rw_trirotate_old.cpp',
        # A2 族（mrs 基址形态）5 件 @412d087f/44ce47d0/9d3b9f0e/cc953428
        'agu_mrs_tls_base_old.cpp',
        'agu_mrs_chain_old.cpp',
        'agu_mrs_far_offset_old.cpp',
        'agu_mrs_cntvct_old.cpp',
        'agu_mrs_dual_base_old.cpp',
        # B2 族（地址合成依赖链）5 件 @1a4bcc8b..79de9053
        'dep_addr_synth_old.cpp',
        'dep_addr_synth_scaled_old.cpp',
        'dep_addr_synth_carry_old.cpp',
        'dep_addr_synth_dual_old.cpp',
        'dep_addr_synth_reverse_old.cpp',
        # E2 族（L2/L3 滑窗）5 件 @dd90d818..0d39da44
        'rw_l2_slide_old.cpp',
        'rw_l2_slide_rnd_old.cpp',
        'rw_l2_slide_pingpong_old.cpp',
        'rw_l2_slide_alu_old.cpp',
        'rw_l3_slide_old.cpp',
    )

    old_lib = static_library(
        'tests_0203_old',
        old_sources,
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
        old_lib,
    ]
endif
