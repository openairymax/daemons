# Copyright (c) 2026 SPHARX. All Rights Reserved. "From data intelligence emerges."
# AgentRT Daemon 模块顶层构建文件

airy_print_info("[DAEMON] Configuring daemon module")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 统一 daemon 二进制输出目录
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# 0.1.16 B4（include 面收口，2026-09-14 裁决③）：daemons 服务面是 corekern
# 头（ipc.h/error.h/task.h 等）的唯一外部合法消费者（第 2 句架构铁律：内核
# 机制只被 daemon 服务面访问）。此处目录级注入使 daemon 树的 include 解析
# 行为与收口前一致；gateway/CLI/cupolas 等客户端面不在本目录作用域内，
# 不再看见内核头。路径由根 CMakeLists 的 AIRY_COREKERN_INCLUDE_DIR 提供
# （源码模式 = 源码树；预编译模式 = 预编译镜像）。
if(AIRY_COREKERN_INCLUDE_DIR)
    include_directories(${AIRY_COREKERN_INCLUDE_DIR})
endif()

# 构建选项
option(BUILD_TESTS "Build all unit tests" ON)
option(BUILD_COVERAGE "Build with code coverage support" OFF)
option(BUILD_ALL_PLATFORMS "Build for all platforms (cross-compile)" OFF)

# P25 模式（daemons 全树，2026-09-06 wave-4 #110 实证）：daemon 链测试
# 整树在 Windows 排除——测试目标直接引用 POSIX 头面（sys/socket.h 等），
# MSVC 无 mmap/dirent 运行语义，GNU warning flags 亦非 cl 合法参数
# （D8021，40 处）。覆盖由 POSIX 腿保障；Windows 侧 G2 只跑基础库层
# ctest，daemon 面产品编译先行（G1）。子目录已守卫的（common/tests
# 等 NOT WIN32）与此中央开关双重保险。
if(WIN32)
    set(BUILD_TESTS OFF)
    # 排除必须留痕：此前只写在注释里，configure 日志无从判断「Windows 腿
    # 少掉的用例是平台排除还是注册丢失」，跨平台用例数差异因此只能靠猜。
    airy_print_warn("daemons: Windows 不注册 daemon 链测试（P25），"
                    "覆盖由 Linux/macOS 腿承担")
endif()

# 版本信息：目录级注入编译定义（R-0 尾巴：启动日志版本标识）。子目录
# 在其后 add_subdirectory，全部 daemon 目标可见；daemon_boot 启动横幅
# 单点消费，部署排障可从 <daemon>_d.out 直接判读构建版本。
set(DAEMON_VERSION "${PROJECT_VERSION}")
add_compile_definitions(DAEMON_VERSION="${DAEMON_VERSION}")

# 打印构建配置
airy_print_info("========================================")
airy_print_info("  AgentRT Daemon Build Configuration")
airy_print_info("========================================")
airy_print_info("  Version:     ${DAEMON_VERSION}")
airy_print_info("  Build Type:  ${CMAKE_BUILD_TYPE}")
airy_print_info("  C Compiler:  ${CMAKE_C_COMPILER}")
airy_print_info("  Build Tests: ${BUILD_TESTS}")
airy_print_info("  Coverage:    ${BUILD_COVERAGE}")
airy_print_info("========================================")

# 包含 common 模块（兼容层）
add_subdirectory(common)

# 0.1.20 §13.17.45 批次七：LLM 传输机制格（非 daemon 静态库 airy_llm_transport）。
# 必须先于 llm_d 装配——llm_d 的 airy_llm_service 以 PUBLIC 链接它。
add_subdirectory(providers)

# 包含各个服务模块
add_subdirectory(gateway_d)
add_subdirectory(llm_d)
add_subdirectory(tool_d)
add_subdirectory(monit_d)
add_subdirectory(sched_d)
add_subdirectory(market_d)
add_subdirectory(channel_d)
add_subdirectory(notify_d)
# 0.1.19 R7（daemon 整编 15→14）：hook_d 并入 notify_d——hook 面为
# notify_d 第二 listener（POSIX unix hook.sock / Windows TCP 走 SSoT
# AIRY_PORT_HOOK），per-conn face 分派，12 个 hook 方法载荷保真直迁；
# gateway hook.* 改路由。
# 0.1.9 M4（daemon 整编 18→15）：plugin_d → tool_d（插件 dlopen 执行域
# 随迁 tool_d，plugin_* 方法在 tool 命名空间登记，gateway 改路由）；
# observe_d / info_d → monit_d（双 Prometheus /metrics 收敛，系统信息
# 采集与可观测同域，observe_* / info_* 方法在 monit 命名空间登记）。
# Phase 3：执行体集中化重构 — 新增 daemon（mem.* / agent.* / a2a.* 命名空间）
add_subdirectory(mem_d)
add_subdirectory(agent_d)
add_subdirectory(a2a_d)
# 双思考系统：CoreLoopThree 认知引擎接入（think.* 命名空间）
add_subdirectory(think_d)
# 0.1.19 §255：cupolas_d（含 airy_security_dome 策略单元）源码已随产品壳
# 迁出至 products/cupolas/daemon/，由 agentrt 顶层装配区挂入构建——策略
# 宿主不随本目录装配，机制核目录（daemons/common）不感知穹顶实现。
# 数学外挂计算服务（maths.* 命名空间）：表达式/统计求值，从 LLM 剥离计算
add_subdirectory(maths_d)
# daemon 集群监管者（0.1.18 §12.13 B13）：声明驱动调谐，V13.5 零项目库链接
add_subdirectory(supervisor_d)

# 全局测试支持
if(BUILD_TESTS)
    enable_testing()
    airy_print_ok("  Unit tests:  ENABLED")
    
    # 收集所有测试（GTest 已在根 CMakeLists.txt 中查找）
    if(AIRY_HAS_GTEST)
        airy_print_ok("  GTest:       FOUND")
    else()
        airy_print_warn("  GTest:       NOT FOUND (tests may use custom framework)")
    endif()
else()
    airy_print_warn("  Unit tests:  DISABLED")
endif()

# 打印覆盖率和分析信息
if(BUILD_COVERAGE)
    airy_print_ok("  Coverage:    ENABLED")
    airy_print_info("  Coverage Target: ${COVERAGE_TARGET}%")
    airy_print_info("  Note: Use 'make coverage' to generate coverage reports")
    
    # 查找覆盖率工具
    find_program(LCOV NAMES lcov)
    find_program(GENHTML NAMES genhtml)
    
    if(LCOV AND GENHTML)
        # 添加覆盖率报告目标
        add_custom_target(coverage
            COMMAND ${LCOV} --capture --directory ${CMAKE_BINARY_DIR} --output-file coverage.info
            COMMAND ${LCOV} --remove coverage.info '/usr/*' --output-file coverage.info
            COMMAND ${GENHTML} coverage.info --output-directory ${CMAKE_BINARY_DIR}/coverage_report
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            COMMENT "Generating coverage report..."
        )
        
        # 添加覆盖率清理目标
        add_custom_target(coverage-clean
            COMMAND ${CMAKE_COMMAND} -E remove -f *.gcda *.gcno coverage.info
            COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_BINARY_DIR}/coverage_report
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            COMMENT "Cleaning coverage data..."
        )
    else()
        airy_print_warn("  Warning: lcov/genhtml not found - coverage report disabled")
    endif()
endif()

airy_print_info("========================================")

# 打印所有子项目状态
airy_print_info("")
airy_print_info("Sub-modules:")
airy_print_info("  - gateway_d : ${CMAKE_CURRENT_SOURCE_DIR}/gateway_d")
airy_print_info("  - llm_d     : ${CMAKE_CURRENT_SOURCE_DIR}/llm_d")
airy_print_info("  - tool_d    : ${CMAKE_CURRENT_SOURCE_DIR}/tool_d")
airy_print_info("  - monit_d   : ${CMAKE_CURRENT_SOURCE_DIR}/monit_d")
airy_print_info("  - sched_d   : ${CMAKE_CURRENT_SOURCE_DIR}/sched_d")
airy_print_info("  - market_d  : ${CMAKE_CURRENT_SOURCE_DIR}/market_d")
airy_print_info("  - channel_d : ${CMAKE_CURRENT_SOURCE_DIR}/channel_d")
airy_print_info("  - notify_d  : ${CMAKE_CURRENT_SOURCE_DIR}/notify_d (hook 面并户)")
airy_print_info("  - mem_d     : ${CMAKE_CURRENT_SOURCE_DIR}/mem_d")
airy_print_info("  - agent_d   : ${CMAKE_CURRENT_SOURCE_DIR}/agent_d")
airy_print_info("  - a2a_d     : ${CMAKE_CURRENT_SOURCE_DIR}/a2a_d")
airy_print_info("  - think_d   : ${CMAKE_CURRENT_SOURCE_DIR}/think_d (双思考系统 Thinkdual)")
airy_print_info("  - maths_d   : ${CMAKE_CURRENT_SOURCE_DIR}/maths_d (数学外挂计算服务)")
airy_print_info("")

# 安装支持
# M0-L5（0.1.9）：不再批量安装 common/include/* 到 include/agentrt。
# 该目录为 IRON-6 迁移后的兼容层（纯 re-export 头内容为相对 ../commons 引用，
# 安装后不可解析）+ daemon 框架源码树内头；全仓（agentrt/tools/products）
# 零消费者使用该安装面，继续安装只会形成误导性的"第二公共 API 面"。
# daemon 服务头（下方各 daemon include/）按各自意图保留；daemon 框架对外
# 统一安装面设计并入 0d/0.2.x（权威头随装 + re-export 退役）。

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/gateway_d/include/
    DESTINATION include/agentrt
    FILES_MATCHING PATTERN "*.h"
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/llm_d/include/
    DESTINATION include/agentrt
    FILES_MATCHING PATTERN "*.h"
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/tool_d/include/
    DESTINATION include/agentrt
    FILES_MATCHING PATTERN "*.h"
)

# 0.1.19 §287：mem_d svc 头（svc_mem_d.h）同判据摘除，四契约头
# mem_service/cache/compress/ledger.h 随下潜进 src/ 各域（消费面全部户内）。
# 0.1.19 §254b/§255：cupolas_d include 面安装由其自身 CMakeLists 自持
# （产品壳 daemon/ 目录，经顶层装配区挂入）。
# 0.1.19 §281：a2a_d/maths_d svc 头为 codegen 户内产物（消费面全部户内），
# 父级与户内 install(DIRECTORY) 按判据摘除（think_d/channel_d 判例同源）。
# 0.1.19 §285：agent_d svc 头（svc_agent_d.h）同判据摘除，include/ 仅存
# codegen 户内产物。
# 0.1.19 §286：sched_d svc 头（svc_sched_d.h）同判据摘除，契约头
# scheduler_service.h 随五域折叠下潜 src/service/（消费面全部户内）。

# 导出项目配置
# 0.1.19 §254b/§255：cupolas_d 构建位由顶层装配区承接（源码现居产品壳），
# 本目录 configure 期无该 TARGET，条件与列表均摘除（cupolas_d 不随 daemon
# export set 导出，build-tree 消费经根装配序直链）。
if(TARGET svc_common AND TARGET gateway_d AND TARGET llm_d AND TARGET tool_d
   AND TARGET monit_d AND TARGET sched_d AND TARGET market_d
   AND TARGET channel_d AND TARGET notify_d
   AND TARGET mem_d AND TARGET agent_d AND TARGET a2a_d
   AND TARGET think_d AND TARGET maths_d
   AND TARGET supervisor_d)
    # 注意：仅导出 daemon 可执行文件（svc_common 导出限制见下）。
    # svc_common 是 STATIC 库且 PUBLIC 链接 airy_common/airy_compile_defs/
    # airy_platform_libs（0.1.19 §254b 起 cupolas 直链已消解，改经策略单元
    # airy_security_dome），若将其加入 export(TARGETS) 列表，
    # 则要求上述传递依赖也在同一 export set（它们定义于 commons 等
    # 独立 CMakeLists.txt，无法在本文件加入）。daemon 可执行文件对 svc_common
    # 及 service 库均为 PRIVATE 链接，不产生 INTERFACE_LINK_LIBRARIES 传递要求，
    # 因此单独导出可执行文件即可满足 build-tree 消费场景。
    export(TARGETS gateway_d llm_d tool_d
                  monit_d sched_d market_d channel_d
                  notify_d
                  mem_d agent_d a2a_d
                  think_d maths_d
                  supervisor_d
        FILE "${CMAKE_CURRENT_BINARY_DIR}/agentrt-daemon-targets.cmake"
    )
    export(PACKAGE agentrt-daemon)
endif()

# ==================== 生产安装：daemon 二进制 ====================
# cmake --install --prefix $AIRY_HOME → daemon 装到 $AIRY_HOME/bin。
# 与 bootstrap AIRY_HOME/bin、agent_build_agents_pypath 的 AIRY_LIB_DIR
# 回退组成完整生产安装（AIRY_HOME 体系，K8s 节点运行时根类比）。
# 0.1.19 §254b/§255：cupolas_d 二进制安装由其自身 CMakeLists 自持（产品壳）。
# 0.1.19 §341：gateway_d 依赖产品件 gateway-dispatch，产品缺席时该目标不生成；
# install 目标表按实际 TARGET 动态收集，避免机制核 standalone 装配被产品
# 缺席击穿（export 块维持全量守卫，缺席即不导出）。
set(_airy_daemon_bins
    gateway_d llm_d tool_d monit_d sched_d market_d channel_d
    notify_d mem_d agent_d a2a_d think_d maths_d supervisor_d)
set(_airy_daemon_inst)
foreach(_db IN LISTS _airy_daemon_bins)
    if(TARGET ${_db})
        list(APPEND _airy_daemon_inst ${_db})
    endif()
endforeach()
if(_airy_daemon_inst)
    install(TARGETS ${_airy_daemon_inst} RUNTIME DESTINATION bin)
endif()

# ==================== 0.1.9 §5.1 链接白名单门禁：14 daemon 节点登记 ====================
# 每个 daemon 目标的允许链接库集登记于 cmake/link-whitelist.txt（SSoT）；
# 此处统一收集实际链接供 airy_depgraph 构建期校验。架构约束：
# daemon 之间禁进程内符号引用（跨界调用必须走 svc_common 总线）——
# 未来新增未登记的跨 daemon/模块链接即 fail-closed。
# 白名单路径由 airy_linkgate.cmake 单点定义，调用点零路径知识。
# gateway_d 已在自身 CMakeLists 收集（含 airy_gateway_service），不重复。
# 0.1.19 §254b/§255：cupolas_d 与 airy_security_dome 的收集随构建位由根
# 装配块执行（源码居产品壳 daemon/），本目录不枚举 cupolas_d。
foreach(_dg llm_d tool_d monit_d sched_d market_d channel_d notify_d
           mem_d agent_d a2a_d think_d maths_d supervisor_d)
    if(TARGET ${_dg})
        airy_linkgate_collect(${_dg})
    endif()
endforeach()
