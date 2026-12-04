# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# instr_cover/: 未覆盖 CPU 指令移植工程目录（2026-12-04，51 件 633 清单
# ——见 docs/superpowers/plans/2026-12-04-instr-cover-51-port.md）。
# 10 类面逐件真覆盖：BPU/I-cache/整除/FP 除开方/异常中断/电源 C-state
# （38 件移植）+ 虚拟化 9/硬件自检 3/x87 1（13 件 ARM64 架构不可达，
# 文档声明不写假件）。
# 自门控同 supplement/：aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    instr_cover_sources = files(
        # 批 A：整数除法 SDIV/UDIV 7 件（633 idiv 系列——ARM64 零覆盖指令）
        'idiv_family.cpp',
        # 批 B：FP 除法/开方 3 件（sqrt/vdivps_avx512/math_avx512f）
        'fp_div_sqrt_family.cpp',
        # 批 C：BPU 分支预测 11 件（bp_*/branch_tree*/branches_ooo_jit）
        'branch_family.cpp',
        # 批 D：I-cache 容量 4 件（text1-4）
        'text_family.cpp',
        # 批 E：异常/中断/特权转换 6 件
        'excpt_family.cpp',
        # 批 F：电源许可/C-state 7 件（sleep 族/uncore/flip x2）
        'power_family.cpp',
    )

    instr_cover_lib = static_library(
        'tests_instr_cover',
        instr_cover_sources,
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
        instr_cover_lib,
    ]
endif
