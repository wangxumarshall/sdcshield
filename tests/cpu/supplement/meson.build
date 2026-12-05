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
        # 批次 5：真非对齐向量原子（原 atomic_simd_{128,256}_unaligned 假件真覆盖版）
        'atomic_simd_unaligned_v2.cpp',
        # 批次 6：真 NEON 128b 载荷原子（原 atomic_simd_128 GPR 对假件真覆盖版）
        'atomic_simd_128_neon.cpp',
        # 批次 7：512b 共享通道撕裂（原 atomic_simd_512 独占通道假件真覆盖版）
        'atomic_simd_512_shared.cpp',
        # 批次 8：翻译域切换（原 mmu_split_tlb 名义 ASID 假件真覆盖版）
        'mmu_domain_switch.cpp',
        # 批次 9：NUMA 亲和差分（原 probe_e 假 mbind 件真覆盖版）
        'numa_affinity_diff.cpp',
        # 批次 10：L2 受控驻留（原 L2_cache 85 件 tier 语义假件真覆盖版）
        'l2_residency_controlled.cpp',
        # supplement_real 工程（2026-12-05 起，158 件逐件真覆盖——
        # 同负载 + 覆盖修正，计划 docs/superpowers/plans/
        # 2026-12-05-supplement-158-real.md；<旧件 id>_real 命名）：
        # U1：同簇单锁（spinlock_same_core 同负载真绑定版）
        'spinlock_same_core_real.cpp',
        # U2：跨域单锁（spinlock_cross_socket 同负载双域绑定版）
        'spinlock_cross_socket_real.cpp',
        # U6：跨行锁/数据对（crosses_cacheline 同负载 1B 行界梯度版）
        'spinlock_crosses_cacheline_real.cpp',
        # U7：真非对齐 seqlock 载荷（{128,256}_unaligned 同负载版，一文件双测试）
        'atomic_simd_unaligned_real.cpp',
        # U8：NEON 通路 128b 载荷（atomic_simd_128 同负载版）
        'atomic_simd_128_real.cpp',
        # U9：共享通道 512b 载荷（atomic_simd_512 同负载版）
        'atomic_simd_512_real.cpp',
        # U10-1：翻译域翻转+页别名（mmu_split_tlb_arm 同负载+域切换轴版）
        'mmu_split_tlb_arm_real.cpp',
        # U3：mesh 协作负载 19 件同负载版（一文件多测试，宽度轴
        # sse/avx2/avx512→NEON 1/2/4 向量组 + NUMA 定向分账修正）
        'mesh_real.cpp',
        # U13：L2_cache 全族 85 件 A 口径同负载版（tier 块负载 +
        # CAS 单 worker 精确 touch 真驻留修正）
        'l2_real.cpp',
        # U11：probe_e 双件（movbe 基线负载 + mbind 返回值核验修正）
        'probe_e_real.cpp',
    )

    # 批次 11：SVE FMA 尾数穷举——SVE intrinsic 需 +sve 目标，独立库
    # （sve/meson.build 纪律：+sve 不进 NEON 基线库，防 GCC 把 NEON 件
    # 自动向量化成 SVE 指令、在无 SVE 机器上 SIGILL）。
    supplement_sve_sources = files(
        'sve_fma_tail_exhaustive.cpp',
        # supplement_real U4：sve/mesh 18 件同负载版（SVE 载荷 + NUMA
        # 定向分账修正；本机验 SKIP 路径，SVE 面 gem5 引擎代表续验）
        'sve_mesh_real.cpp',
        # supplement_real U12：sve/fma 11 件零 IO 版（去 IO 主导修正；
        # 同上 SKIP 验证 + gem5 续验边界）
        'sve_fma_real.cpp',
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

    supplement_sve_lib = static_library(
        'tests_supplement_sve',
        supplement_sve_sources,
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
            '-march=armv8.2-a+sve',
        ],
    )

    sandstone_tests += [
        supplement_sve_lib,
    ]
endif
