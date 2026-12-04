# Copyright 2025 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0
#
# supplement/: 假覆盖修复工程目录（2026-12-04，11 批次——见
# docs/superpowers/plans/2026-12-04-supplement-fake-coverage.md）。
# 每批一个真覆盖微架构的新测试件，修复仓内"名义件在场、微架构面实际
# 未实现"的 11 项假覆盖（同核/跨socket 争用、mesh 定向拓扑、行边界原子、
# 非对齐向量原子、128b NEON 载荷原子、512b 共享撕裂、翻译域切换、
# NUMA 亲和差分、L2 受控驻留、SVE FMA 尾数穷举）。
# 自门控模式抄 tests/cpu/arm64/meson.build：整个 subdir 只在 aarch64
# 守卫内进入，x86-64 零改动。纯 NEON 基线（armv8.1-a）；SVE 件由框架
# spec 探测在运行时门控（ARM64_REQUIRES_SVE），不要求构建期 +sve。

if host_machine.cpu_family() == 'aarch64'
    supplement_sources = files(
        # 批次 1：同簇锁争用（原 spinlock_same_core 假件真覆盖版）
        'spinlock_cluster_contention.cpp',
        # 批次 2：跨域配对锁争用（原 spinlock_cross_socket 假件真覆盖版）
        'spinlock_socket_contention.cpp',
        # 批次 3：定向互连拓扑（原 mesh 51 件假拓扑真覆盖版）
        'mesh_directed_topology.cpp',
        # 批次 4：行边界原子（原 spinlock_crosses_cacheline 假件真覆盖版）
        'atomic_line_boundary_1b.cpp',
    )

    # 空源骨架阶段不建库；每批追加文件到上面 files() 列表即自动生效。
    if supplement_sources.length() > 0
        supplement_lib = static_library(
            'tests_supplement',
            supplement_sources,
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
            supplement_lib,
        ]
    endif
endif
