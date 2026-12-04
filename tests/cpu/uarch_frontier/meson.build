# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# uarch_frontier/: 边缘微架构面工程（2026-12-04，5 件——见
# docs/superpowers/plans/2026-12-04-uarch-frontier-5.md）。
# ROB 控制位双形态互检 / DC ZVA+CIVAC 缓存维护 / SB 深度饱和 /
# 预取器 stride 变奏——审计框架外最后四个可做面。
# 自门控同 supplement/：aarch64 guard，x86-64 untouched。

if host_machine.cpu_family() == 'aarch64'
    uarch_frontier_sources = files(
        'rob_dualpath.cpp',
        'dc_maint_family.cpp',
        'sb_saturation.cpp',
        'prefetch_stride.cpp',
    )

    uarch_frontier_lib = static_library(
        'tests_uarch_frontier',
        uarch_frontier_sources,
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
        uarch_frontier_lib,
    ]
endif
