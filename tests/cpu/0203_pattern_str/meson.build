# Copyright 2026 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# 0203_pattern_str/: 0203 panic 指令序列压力件——写侧多 str 谱系
#（2026-12-13 用户指令目录化：多次 str 终值/同址 WAW/四连写/五连写
# 回环等写侧检测臂自 0203_pattern 迁入，判读/战役层按目录独立成组）。
# 谱系：gpr_multi_str{2,3}（同值多路 str 延迟终值四归因链）/
# rot_consume_wb_waw{,_d1,_d3}（同址异值双存三档）+ rw_flood_chase{,_waw}
#（K8 在飞×四连写洪流/两同址对 CROSS-PAIR）+ wr{5,8,16}_reload（五/八/
# 十六连写读回环，same_slot WAW 档 env 开关）。wr_shared.h / rot_shared.h
# 共享底盘同迁（0203_pattern D 族经 ../0203_pattern_str/ 相对路径引用）。
# 全 BETA（--quality=-1 在册）；aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    str_sources = files(
        'gpr_multi_str.cpp',
        'printk_text_vortex_multi_str.cpp',
        'multi_str_variants.cpp',
        'rot_consume_wb_waw.cpp',
        'rw_flood_chase.cpp',
        'wr5_reload.cpp',
        'wr8_reload.cpp',
        'wr16_reload.cpp',
    )

    str_lib = static_library(
        'tests_0203_pattern_str',
        str_sources,
        build_by_default: false,
        include_directories: [
            framework_incdir,
            include_directories('.'),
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
        str_lib,
    ]
endif
