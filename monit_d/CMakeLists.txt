# Copyright (c) 2026 SPHARX. All Rights Reserved.
# Monitor 服务构建文件


set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 查找依赖
# Threads found by root CMakeLists.txt
# PkgConfig found by root CMakeLists.txt
# cJSON found by root CMakeLists.txt (AIRY_HAS_CJSON)
if(NOT AIRY_HAS_CJSON)
    airy_print_warn("libcjson not found, JSON features may be limited")
endif()

# ==================== 路径设置 ====================
# agentrt/daemons/common 兼容层路径
set(DAEMON_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)
set(DAEMON_COMMON_INCLUDE_DIR ${DAEMON_COMMON_DIR}/include)

# commons 统一基础库路径
set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../commons)
set(COMMONS_INCLUDE_DIR ${COMMONS_DIR})

# ==================== Monitor 服务静态库 ====================
# 提取 service/observe/info/export 四域为独立静态库，供 monit_d
# 可执行文件和集成测试共用，消除桩函数依赖。
# 排除 main.c（含 main()）。
# service.c 按单一职责拆分（2026-08-27）：
#   service/service.c            生命周期与配置域（create/destroy/reload_config）
#   service/service_subsystems.c 指标/日志/告警/健康/报告域
#   service/service_agent_trace.c Agent 执行追踪域（loop 检测等）
#   service/service_trace_export.c 轨迹导出域（JSON/文本投影）
#   service/service_trace_query.c  轨迹查询与句柄操作域
set(MONIT_SERVICE_SOURCES
    src/service/service.c
    src/service/service_subsystems.c
    src/service/service_agent_trace.c
    src/service/service_trace_export.c
    src/service/service_trace_query.c
    src/export/prometheus_exporter.c
    src/observe/observe_rpc.c
    src/observe/observe_http.c
    src/info/info_rpc.c
)

add_library(airy_monit_service STATIC ${MONIT_SERVICE_SOURCES})

# 平台特定配置
if(WIN32)
    target_compile_definitions(airy_monit_service PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
elseif(UNIX)
    target_compile_definitions(airy_monit_service PRIVATE
        AIRY_PLATFORM_LINUX=1
        _GNU_SOURCE
    )
endif()

# 包含目录 - 兼容层和 commons
# 内部头仅自用：src 区不对外传播（0.1.19 F4 收敛）
target_include_directories(airy_monit_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${COREKERN_INCLUDE_DIR}
)

target_include_directories(airy_monit_service PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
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
)

target_include_directories(airy_monit_service PRIVATE
    ${CJSON_INCLUDE_DIRS}
)

# 链接库：svc_common 提供 daemon 公共层 + commons 传递依赖
target_link_libraries(airy_monit_service PUBLIC svc_common)
# 告警指标喂入（mem.heap_ratio / oom.pressure_level）取自 corekern 的
# airy_mem_stats/airy_oom_get_pressure。只取头文件路径、不链接
# airy_core：链接会连带注入 PUBLIC 宏 AIRY_USE_SCHEDULER_THREAD_IMPL，
# 改变本库各 TU 的线程声明路径（observe_rpc/info_rpc 隐式声明回归）。
set(COREKERN_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../atoms/corekern/include)

if(AIRY_HAS_CJSON)
    if(cJSON_FOUND)
        target_link_libraries(airy_monit_service PUBLIC cjson)
    elseif(CJSON_FOUND AND CJSON_LIBRARIES)
        target_link_libraries(airy_monit_service PUBLIC ${CJSON_LIBRARIES})
    endif()
endif()

if(UNIX)
    target_link_libraries(airy_monit_service PUBLIC Threads::Threads airy_platform_libs)
endif()

# 编译选项
if(NOT MSVC)
target_compile_options(airy_monit_service PRIVATE
    -Wall -Wextra -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

# ==================== Monitor daemon 可执行文件 ====================
# gen5 SSoT 装配（.manifest → modules/sources.cmake）：入口 main.c /
# daemon 配置与端点策略 svc.c 由 daemon_gen.py 生成；RPC 方法域
# monit_rpc.c 为手写业务源。service/observe/info 域单独编译为
# airy_monit_service 静态库（上方），不入 ${MONIT_D_SOURCES}，避免重复编译。
include(${CMAKE_CURRENT_SOURCE_DIR}/modules/sources.cmake)

add_executable(monit_d ${MONIT_D_SOURCES})

if(WIN32)
    target_compile_definitions(monit_d PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
    target_link_libraries(monit_d PRIVATE ws2_32 bcrypt)
elseif(UNIX)
    target_link_libraries(monit_d PRIVATE Threads::Threads airy_platform_libs)
endif()

target_include_directories(monit_d PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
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
    ${CJSON_INCLUDE_DIRS}
)

target_link_libraries(monit_d PRIVATE
    airy_monit_service
    airy_core # WS-8 8.4.1: corekern link for airy_init() in main.c
    Threads::Threads
)
# 0.1.19 §254b: boot 接线 vault 策略单元（daemon_dome_init_pep/_cleanup 符号面）
target_link_libraries(monit_d PRIVATE airy_security_dome)

if(NOT MSVC)
target_compile_options(monit_d PRIVATE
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

# 安装规则
install(TARGETS monit_d DESTINATION bin)
