# Copyright (c) 2026 SPHARX. All Rights Reserved.
# Agent 服务构建文件（agent.* 命名空间）


set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 查找依赖
# Threads found by root CMakeLists.txt
# cJSON found by root CMakeLists.txt (AIRY_HAS_CJSON)
if(NOT AIRY_HAS_CJSON)
    airy_print_warn("libcjson not found, JSON features may be limited")
endif()

# ==================== 路径设置 ====================
set(DAEMON_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)
set(DAEMON_COMMON_INCLUDE_DIR ${DAEMON_COMMON_DIR}/include)

set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../commons)
set(COMMONS_INCLUDE_DIR ${COMMONS_DIR})
# 委派原语（N-8）：airy_delegate.h 为 coreloopthree 公共契约头，其内部
# 引 airy_rt.h（corekern）。二者均非 commons 面，须显式补目录（sched_d
# 同型先例：atoms 的 include 面只对显式消费者开放）。
set(ATOMS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../atoms)

# ==================== Agent 服务静态库 ====================
# service 域独立静态库，供 agent_d 可执行文件与单元测试共用，
# 消除桩函数依赖。排除 main.c（含 main()）。
set(AGENT_SERVICE_SOURCES
    src/service/service.c
    src/service/service_child.c        # Agent 服务-子进程域（跨平台公共部分）
    src/service/service_child_posix.c  # Agent 服务-子进程 fork/pipe 传输
    src/service/service_child_win.c    # Agent 服务-子进程 CreateProcess/Job 传输
    src/service/service_child_win_cmd.c # Agent 服务-子进程 Windows 命令行构造域
    src/service/service_spawn.c   # Agent 服务-spawn 域
    src/service/service_invoke.c  # Agent 服务-调用/会话域
    src/service/service_stats.c   # Agent 服务-状态/统计域
)

add_library(airy_agent_service STATIC ${AGENT_SERVICE_SOURCES})

# 平台特定配置
if(WIN32)
    target_compile_definitions(airy_agent_service PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
elseif(UNIX)
    target_compile_definitions(airy_agent_service PRIVATE
        AIRY_PLATFORM_LINUX=1
        _GNU_SOURCE
    )
endif()

# 内部头仅自用：src 区不对外传播（0.1.19 F4 收敛）
target_include_directories(airy_agent_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_include_directories(airy_agent_service PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}/include
    ${COMMONS_INCLUDE_DIR}/platform/include
    ${COMMONS_INCLUDE_DIR}/utils/error
    ${COMMONS_INCLUDE_DIR}/utils/logging
    ${COMMONS_INCLUDE_DIR}/utils/config_unified
    ${COMMONS_INCLUDE_DIR}/utils/memory
    ${COMMONS_INCLUDE_DIR}/utils/string
    ${COMMONS_INCLUDE_DIR}/utils/sync
    ${COMMONS_INCLUDE_DIR}/utils/cache
    ${COMMONS_INCLUDE_DIR}/utils/compat
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    ${COMMONS_INCLUDE_DIR}/utils/ds
)

target_include_directories(airy_agent_service PRIVATE
    ${CJSON_INCLUDE_DIRS}
)

# 链接库：svc_common 提供 daemon 公共层
target_link_libraries(airy_agent_service PUBLIC svc_common)

if(AIRY_HAS_CJSON)
    if(cJSON_FOUND)
        target_link_libraries(airy_agent_service PUBLIC cjson)
    elseif(CJSON_FOUND AND CJSON_LIBRARIES)
        target_link_libraries(airy_agent_service PUBLIC ${CJSON_LIBRARIES})
    endif()
endif()

if(UNIX)
    target_link_libraries(airy_agent_service PUBLIC Threads::Threads airy_platform_libs)
endif()

if(NOT MSVC)
target_compile_options(airy_agent_service PRIVATE
    -Wall -Wextra -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

# ==================== Agent daemon 可执行文件 ====================
# gen5 SSoT 装配（.manifest → modules/sources.cmake）：入口 main.c /
# daemon 配置与端点策略 svc.c 由 daemon_gen.py 生成；rpc 双方法壳域
# agent_d_rpc.c + agent_run_rpc.c、monitor 监控域 agent_d_monitor.c
# （POSIX）、run 引擎域 agent_run_engine/ledger/loop/stream.c 为手写
# 业务源。
include(${CMAKE_CURRENT_SOURCE_DIR}/modules/sources.cmake)

add_executable(agent_d ${AGENT_D_SOURCES})

if(WIN32)
    target_compile_definitions(agent_d PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
    target_link_libraries(agent_d PRIVATE airy_common ws2_32 bcrypt)
elseif(UNIX)
    target_link_libraries(agent_d PRIVATE airy_common Threads::Threads airy_platform_libs)
endif()

target_include_directories(agent_d PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}/include
    ${COMMONS_INCLUDE_DIR}/platform/include
    ${COMMONS_INCLUDE_DIR}/utils/error
    ${COMMONS_INCLUDE_DIR}/utils/logging
    ${COMMONS_INCLUDE_DIR}/utils/config_unified
    ${COMMONS_INCLUDE_DIR}/utils/memory
    ${COMMONS_INCLUDE_DIR}/utils/string
    ${COMMONS_INCLUDE_DIR}/utils/sync
    ${COMMONS_INCLUDE_DIR}/utils/cache
    ${COMMONS_INCLUDE_DIR}/utils/compat
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    ${COMMONS_INCLUDE_DIR}/utils/ds
    ${ATOMS_DIR}/corekern/include
    ${ATOMS_DIR}/coreloopthree/include
    ${CJSON_INCLUDE_DIRS}
)

target_link_libraries(agent_d PRIVATE
    airy_agent_service
    airy_core # WS-8 8.4.1: corekern link for airy_init() in main.c
    airy_common
    Threads::Threads
    airy_platform_libs
)
# 0.1.19 §254b: boot 接线 vault 策略单元（daemon_dome_init_pep/_cleanup 符号面）
target_link_libraries(agent_d PRIVATE airy_security_dome)
# N-8：委派生命周期（create/assign/collect/cancel）走 coreloopthree 的
# delegate 原语；静态归档只拉 delegate.o，不再在 daemon 内复制一份状态机。
target_link_libraries(agent_d PRIVATE airy_coreloopthree)

if(NOT MSVC)
target_compile_options(agent_d PRIVATE
    -Wall -Wextra -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

# 测试支持
if(BUILD_TESTS)
    enable_testing()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        add_subdirectory(tests)
    endif()
endif()

# 安装规则（svc 头消费面全部户内，install(DIRECTORY) 摘除，
# market_d/monit_d 判例同源）
install(TARGETS agent_d DESTINATION bin)
