# Gateway Daemon - AgentRT 网关守护进程
# Copyright (C) 2026 SPHARX. All Rights Reserved.
# SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
#
# 架构说明：
#   gateway_d 是 gateway 库的用户空间守护进程包装器。
#   它依赖 gateway 库提供的公共 API (include/gateway.h)，
#   并通过 gateway 库间接调用 agentrt/atoms/syscall 接口。
#
#   依赖链：gateway_d --> airy_gateway_service (静态库) --> gateway 库 (OBJECT) --> agentrt/atoms/syscall + agentrt/atoms/corekern



set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 使用根级依赖检测结果（单一依赖检测点）
# Threads, PkgConfig, OpenSSL, cJSON, libmicrohttpd, libwebsockets
# 已在根 CMakeLists.txt 中统一查找

# ==================== 路径设置 ====================

# Gateway 库路径（同层级的 gateway 模块）
set(GATEWAY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../gateway)
set(GATEWAY_INCLUDE_DIR ${GATEWAY_DIR}/include)
set(GATEWAY_SRC_DIR ${GATEWAY_DIR}/src)

# Atom 模块路径（syscall 接口 + corekern 基础定义）
set(ATOMIC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../atoms)
set(SYSCALL_INCLUDE_DIR ${ATOMIC_DIR}/syscall/include)
set(COREKERN_INCLUDE_DIR ${ATOMIC_DIR}/corekern/include)

# agentrt/daemons/common 兼容层路径
set(DAEMON_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)
set(DAEMON_COMMON_INCLUDE_DIR ${DAEMON_COMMON_DIR}/include)

# commons 统一基础库路径
set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../commons)
set(COMMONS_INCLUDE_DIR ${COMMONS_DIR})

# protocols 协议栈路径
set(PROTOCOLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../protocols)
set(PROTOCOLS_INCLUDE_DIR ${PROTOCOLS_DIR}/include)
# 仅保留 MCP client transport 头路径：gw_mcpclients.c 以外部 MCP client 桥
# 身份消费 mcp_client_*（共享机制），其余厂商适配器头改经 proto_registry 注入。
set(PROTOCOLS_MCP_DIR ${PROTOCOLS_DIR}/standards/mcp)
set(PROTOCOLS_COMMON_INCLUDE_DIR ${PROTOCOLS_DIR}/common/include)

# ==================== 业务面产品件探测 ====================
# 0.1.19 刀H：gateway/src/biz 已迁出至 products/gateway-dispatch，由 agentrt
# 顶层三态探测注入 GATEWAY_DISPATCH_SRC_DIR。业务面是 gateway_d 的必需组成，
# 缺席即整体不装配：不产生半功能 daemon，也不引入桩实现。
if(NOT GATEWAY_DISPATCH_SRC_DIR OR NOT EXISTS "${GATEWAY_DISPATCH_SRC_DIR}/CMakeLists.txt")
    airy_print_warn("[gateway_d] gateway-dispatch product not found; daemon skipped")
    return()
endif()

# ==================== 协议栈开关 ====================
option(AIRY_ENABLE_PROTOCOLS "Enable MCP/A2A/OpenAI protocol stack" ON)

# ==================== Gateway 服务静态库 ====================
# service + protocol/* 为独立静态库，供 gateway_d 可执行文件和集成测试共用，
# 消除桩函数依赖。业务面自 0.1.19 起为 products/gateway-dispatch 产品件，
# 仅在装配根 gateway_d 可执行目标链接（服务库本身零业务符号依赖）。
# 排除 main.c（含 main()）。
# biz 处理器按单一职责拆分（2026-08-11）：
#   gateway_dispatch_handler.c  主分发 + ctx 生命周期 + 协议入口
#   gateway_dispatch_forward.c      命名空间转发（L2 协议客户端 + 白名单）
#   gateway_dispatch_agent.c        agent.run/agent.cancel 转发（M1-1a 引擎下沉后
#                              仅协议转发；引擎见 agent_d agent_run_*）
#   gateway_dispatch_backend.c      MCP/OpenAI/A2A 协议后端
#   gateway_dispatch_hall.c         hall.* 任务看板/事件流/决策链（网关内实现）
#   gateway_dispatch_svcdispatch.c 微核心服务统一派发钩子（2026-08-25 "必须走 syscall"）
#   gateway_dispatch_cap_registry.c    统一能力注册表（cap_key 单一权威源）
set(GATEWAY_SRC_BASE ${GATEWAY_DIR})
include(${GATEWAY_DIR}/cmake/gateway-sources.cmake)

# ==================== 能力注册表代码生成 ====================
# gateway/.manifest 是能力/命名空间/wire 策略的唯一权威源（0.1.19）。
# 生成产物只落构建目录（源码树零生成物，SLOC 账真实），
# schema 非法即构建失败（fail-closed）。
set(GATEWAY_CODEGEN_PY ${GATEWAY_DIR}/../tools/codegen/gateway_gen.py)
set(GATEWAY_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)

add_custom_command(
    OUTPUT ${GATEWAY_GEN_DIR}/gateway_policy_gen.inc
           ${GATEWAY_GEN_DIR}/gateway_sock_gen.inc
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GATEWAY_GEN_DIR}
    COMMAND python3 ${GATEWAY_CODEGEN_PY}
            --manifest ${GATEWAY_DIR}/.manifest
            --out-dir ${GATEWAY_GEN_DIR}
    DEPENDS ${GATEWAY_DIR}/.manifest ${GATEWAY_CODEGEN_PY}
    COMMENT "gateway: generating policy tables from .manifest"
    VERBATIM
)
add_custom_target(gateway_policy_gen
    DEPENDS ${GATEWAY_GEN_DIR}/gateway_policy_gen.inc
            ${GATEWAY_GEN_DIR}/gateway_sock_gen.inc)

# 业务面产品件挂载（0.1.19 刀H）：须在 codegen 目标之后（产品库依赖生成表）
# 与 svc_common/airy_protocols 之后（产品库 PUBLIC 链接二者）。
set(AIRY_GATEWAY_DISPATCH_AGENTRT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(AIRY_GATEWAY_DISPATCH_GEN_DIR "${GATEWAY_GEN_DIR}")
add_subdirectory("${GATEWAY_DISPATCH_SRC_DIR}" gateway_dispatch)

# 本 daemon 自有源装配清单（五件套④）：service/protocol 域入静态库，
# bootstrap 域入可执行目标（同 llm_d 拆分，服务域重复编译零容忍）。
include(${CMAKE_CURRENT_SOURCE_DIR}/modules/sources.cmake)
set(GATEWAY_SERVICE_SOURCES
    ${GATEWAY_D_SVC_SOURCES}
)

if(AIRY_ENABLE_PROTOCOLS)
    list(APPEND GATEWAY_SERVICE_SOURCES
        ${GATEWAY_D_PROTOCOL_SOURCES}
    )
    airy_print_ok("[gateway_d] Protocol stack: ENABLED (MCP/A2A/OpenAI)")
else()
    airy_print_warn("[gateway_d] Protocol stack: DISABLED")
endif()

add_library(airy_gateway_service STATIC ${GATEWAY_SERVICE_SOURCES})
add_dependencies(airy_gateway_service gateway_policy_gen)

if(AIRY_ENABLE_PROTOCOLS)
    target_compile_definitions(airy_gateway_service PRIVATE AIRY_HAS_PROTOCOLS=1)
endif()

# ==================== 平台特定配置 ====================
if(WIN32)
    target_compile_definitions(airy_gateway_service PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
elseif(UNIX)
    target_compile_definitions(airy_gateway_service PRIVATE
        AIRY_PLATFORM_LINUX=1
        _GNU_SOURCE
    )
endif()

# ==================== 包含目录 ====================
# 内部头仅自用：src 区不对外传播（0.1.19 F4 收敛）
target_include_directories(airy_gateway_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
    # 0.1.19: gateway_policy_gen.inc / gateway_sock_gen.inc（构建期生成）
    ${GATEWAY_GEN_DIR}
)

target_include_directories(airy_gateway_service PUBLIC
    # 本模块头文件
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    # Gateway 公共 API（service.c 引用 "gateway.h"）
    ${GATEWAY_INCLUDE_DIR}
    # Gateway 内部头文件（gateway_api.c 引用 http_gateway.h 等）
    ${GATEWAY_SRC_DIR}
    # src/gateway 按协议族分层后的裸名解析面（与 gateway 模块共用同一份
    # 清单，见 cmake/gateway-sources.cmake）
    ${GATEWAY_COMMON_INCLUDE_DIRS}
    ${GATEWAY_SRC_DIR}/utils
    ${GATEWAY_SRC_DIR}/utils/syscall
    # Atom 模块（service.c 引用 "syscalls.h", "airy_rt.h"）
    ${SYSCALL_INCLUDE_DIR}
    ${COREKERN_INCLUDE_DIR}
    # Daemon 兼容层
    ${DAEMON_COMMON_INCLUDE_DIR}
    # Commons 统一基础库
    ${COMMONS_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}/include
    ${COMMONS_INCLUDE_DIR}/platform/include
    ${COMMONS_INCLUDE_DIR}/utils/error
    ${COMMONS_INCLUDE_DIR}/utils/logging
    # S-2 收敛 (2026-08-14): AIRY_LOG_* 权威宏源（logging.h 统一入口已引用）
    ${COMMONS_INCLUDE_DIR}/utils/observability
    ${COMMONS_INCLUDE_DIR}/utils/config_unified
    ${COMMONS_INCLUDE_DIR}/utils/memory
    ${COMMONS_INCLUDE_DIR}/utils/string
    ${COMMONS_INCLUDE_DIR}/utils/sync
    ${COMMONS_INCLUDE_DIR}/utils/cache
    ${COMMONS_INCLUDE_DIR}/utils/compat
    # 网络和IPC模块
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    # 协议栈（契约头 + MCP client transport）
    ${PROTOCOLS_INCLUDE_DIR}
    ${PROTOCOLS_COMMON_INCLUDE_DIR}
    ${PROTOCOLS_MCP_DIR}/include
    # nghttp2 头文件（HTTP/2 支持）— 项目本地副本 commons/include/third_party/
    ${COMMONS_INCLUDE_DIR}/include/third_party
)

target_include_directories(airy_gateway_service PRIVATE
    ${CJSON_INCLUDE_DIRS}
)

# 链接库：svc_common 提供 daemon 公共层，airy_protocols 提供协议栈
# 注意：airy_common 不在此处直接链接，而是通过 svc_common 的 PUBLIC
# 传递依赖处理，避免在链接命令中重复出现导致 LTO 符号解析失败。
target_link_libraries(airy_gateway_service PUBLIC svc_common airy_protocols)

if(UNIX)
    target_link_libraries(airy_gateway_service PUBLIC Threads::Threads airy_platform_libs)
endif()

# 条件包含外部库头文件和定义（使用根级缓存变量）
if(AIRY_HAS_MICROHTTPD)
    target_compile_definitions(airy_gateway_service PRIVATE GATEWAY_HAS_HTTP=1 GATEWAY_HAS_LIBMICROHTTPD=1)
else()
    airy_print_warn("libmicrohttpd not found, HTTP gateway may not compile.")
endif()

if(AIRY_HAS_LIBWEBSOCKETS)
    target_compile_definitions(airy_gateway_service PRIVATE GATEWAY_HAS_WS=1)
    # svc.c 经 ws_gateway_internal.h 把配置写入 ws 后端，需 lws 头文件面。
    if(libwebsockets_FOUND)
        target_include_directories(airy_gateway_service PRIVATE ${libwebsockets_INCLUDE_DIRS})
    elseif(LIBWEBSOCKETS_FOUND)
        target_include_directories(airy_gateway_service PRIVATE ${LIBWEBSOCKETS_INCLUDE_DIRS})
    endif()
else()
    airy_print_warn("libwebsockets not found, WebSocket gateway may not compile.")
endif()

if(AIRY_HAS_HTTP2)
    target_compile_definitions(airy_gateway_service PRIVATE GATEWAY_HAS_HTTP2=1)
    # http2_gateway.h 传递包含 nghttp2.h（头文件内联函数使用 malloc/free 等），
    # 需 AIRY_COMPLIANCE_IMPL 豁免毒化（与 gateway_lib_obj 的 http2_gateway.c 同策略）
    set_source_files_properties(src/svc.c PROPERTIES COMPILE_DEFINITIONS "AIRY_COMPLIANCE_IMPL")
endif()

if(AIRY_HAS_CJSON)
    if(cJSON_FOUND)
        target_link_libraries(airy_gateway_service PUBLIC cjson)
    elseif(CJSON_FOUND)
        target_link_libraries(airy_gateway_service PUBLIC ${CJSON_LIBRARIES})
    endif()
endif()

# 编译选项
if(NOT MSVC)
    target_compile_options(airy_gateway_service PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror=implicit-function-declaration
        -Werror=return-type
        $<$<CONFIG:Debug>:-g -O0>
        $<$<CONFIG:Release>:-O3 -DNDEBUG>
    )
endif()

# ==================== Gateway 库对象（gateway 模块源码） ====================
# gateway 库大量依赖 cJSON，不可用时整个库跳过
if(AIRY_HAS_CJSON)
# 源码清单单一权威源（SSoT）：与 gateway 模块共用 cmake/gateway-sources.cmake，
# 禁止在两侧各自维护源清单（历史教训：双份清单漂移导致 create_error_result
# 未定义链接失败）。
set(GATEWAY_SRC_BASE ${GATEWAY_DIR})
include(${GATEWAY_DIR}/cmake/gateway-sources.cmake)
set(GATEWAY_LIB_SOURCES ${GATEWAY_COMMON_SOURCES})

# nghttp2（HTTP/2 支持）：根级缓存变量 AIRY_HAS_HTTP2 由 gateway 模块探测；
# 若 NGHTTP2_LIBRARY 未缓存则在此补充查找（运行时库可能仅有 .so.14 无 .so 软链接）
if(AIRY_HAS_HTTP2)
    if(NOT NGHTTP2_LIBRARY)
        find_library(NGHTTP2_LIBRARY NAMES nghttp2)
    endif()
    if(NOT NGHTTP2_LIBRARY)
        find_file(NGHTTP2_LIBRARY
            NAMES libnghttp2.so.14 libnghttp2.so.19 libnghttp2.so
            PATHS /usr/lib/x86_64-linux-gnu /usr/lib /usr/local/lib
        )
    endif()
    if(NOT NGHTTP2_LIBRARY)
        set(AIRY_HAS_HTTP2 FALSE CACHE BOOL "nghttp2 available")
        airy_print_warn("[gateway_d] nghttp2 not found, HTTP/2 gateway disabled")
    endif()
endif()

# 创建 gateway 库对象（不安装，仅供 gateway_d 使用）
add_library(gateway_lib_obj OBJECT ${GATEWAY_LIB_SOURCES})

# P0.18.2: 启用 cjson_helpers.h 的 AIRY_HAS_CJSON 守卫，
# 使 CJSON_PARSE_GUARD/CJSON_AUTO_FREE 等宏可见（否则被 #ifdef 跳过，宏当作函数调用导致编译错误）。
target_compile_definitions(gateway_lib_obj PUBLIC AIRY_HAS_CJSON)

if(AIRY_HAS_LIBWEBSOCKETS)
    set_source_files_properties(
        ${GATEWAY_SRC_DIR}/gateway/ws/ws_gateway.c
        ${GATEWAY_SRC_DIR}/gateway/ws/ws_gateway_message.c
        ${GATEWAY_SRC_DIR}/gateway/ws/ws_gateway_callback.c
        PROPERTIES COMPILE_DEFINITIONS "AIRY_COMPLIANCE_IMPL"
    )
endif()

# nghttp2 头文件内部使用 malloc/free/memcpy/memset 等函数，
# 在 AIRY_COMPLIANCE_STRICT 模式下会被 banned_functions.h 毒化，
# 需通过 AIRY_COMPLIANCE_IMPL 豁免（与 ws_gateway.c 同策略）。
# http2_gateway*.c 经共享清单无条件参与编译（缺库为空 TU），豁免必须
# 无条件生效（与 gateway 模块一致），否则缺库平台会因 poisoned 失败。
set_source_files_properties(
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_event.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_frame.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_headers.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_response.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_route.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_session.c
    ${GATEWAY_SRC_DIR}/gateway/http2/http2_gateway_stream.c
    PROPERTIES COMPILE_DEFINITIONS "AIRY_COMPLIANCE_IMPL"
)
# http2_gateway.c 内部使用 AIRY_HAS_HTTP2 宏控制真实/禁用实现
if(AIRY_HAS_HTTP2 AND NGHTTP2_LIBRARY)
    target_compile_definitions(gateway_lib_obj PUBLIC GATEWAY_HAS_HTTP2=1 AIRY_HAS_HTTP2=1)
endif()
target_include_directories(gateway_lib_obj PUBLIC
    ${GATEWAY_INCLUDE_DIR}
    ${GATEWAY_SRC_DIR}
    # src/gateway 按协议族分层后的裸名解析面（与 gateway 模块共用同一份
    # 清单，见 cmake/gateway-sources.cmake）
    ${GATEWAY_COMMON_INCLUDE_DIRS}
    ${GATEWAY_SRC_DIR}/utils
    ${GATEWAY_SRC_DIR}/utils/syscall
    ${SYSCALL_INCLUDE_DIR}
    ${COREKERN_INCLUDE_DIR}
    ${CJSON_INCLUDE_DIRS}
    ${COMMONS_DIR}/include
    ${COMMONS_DIR}/platform/include
    ${COMMONS_DIR}/utils/logging
    # S-2 收敛 (2026-08-14): AIRY_LOG_* 权威宏源（logging.h 统一入口已引用）
    ${COMMONS_DIR}/utils/observability
    # 0.1.19 §60: 任务大厅事件磁盘格式 SSoT（hall_event.h），
    # gateway_hall_store.c 写侧薄委派消费
    ${COMMONS_DIR}/utils/hall
    ${COMMONS_DIR}/utils/error
    ${COMMONS_DIR}/utils/sync
    ${COMMONS_DIR}/utils/compat
    ${COMMONS_DIR}/utils/memory
    ${COMMONS_DIR}/utils/string
    # 0.1.19 §131: 字符串→下标哈希索引 SSoT（hindex.h），gateway 源清单
    # 经 gateway-sources.cmake 共用，故本目标需同样可见
    ${COMMONS_DIR}/utils/ds
     ${COMMONS_DIR}/utils/include
     ${DAEMON_COMMON_INCLUDE_DIR}
     ${DAEMON_COMMON_DIR}/src
     ${PROTOCOLS_INCLUDE_DIR}
     ${PROTOCOLS_COMMON_INCLUDE_DIR}
    # protocols core 子目录：router 供 gateway_protocol_handler.c 解析
    # protocol_detect.h（本目标编译 GATEWAY_COMMON_SOURCES），registry 供
    # gw_boot.c 消费（0.1.19 单元五十九：bridge 死件清退后 adapter/
    # transformers 零消费不再挂载）
     ${PROTOCOLS_DIR}/core/router/include
     ${PROTOCOLS_DIR}/core/registry/include
    # P0.18.2: cJSON 三步曲宏化辅助头文件（cjson_helpers.h）
    ${COMMONS_DIR}/utils/cjson
    # nghttp2 头文件（HTTP/2 支持）— 项目本地副本 commons/include/third_party/
    ${COMMONS_DIR}/include/third_party
)
endif()

# 条件包含外部库头文件和定义（使用根级缓存变量）
# 注意：gateway_lib_obj 仅在 AIRY_HAS_CJSON 时创建，此处必须检查目标存在性
if(AIRY_HAS_MICROHTTPD)
    if(TARGET gateway_lib_obj)
        if(libmicrohttpd_FOUND)
            target_include_directories(gateway_lib_obj PUBLIC ${libmicrohttpd_INCLUDE_DIRS})
        elseif(MICROHTTPD_FOUND)
            target_include_directories(gateway_lib_obj PUBLIC ${MICROHTTPD_INCLUDE_DIRS})
        endif()
        target_compile_definitions(gateway_lib_obj PUBLIC GATEWAY_HAS_HTTP=1 GATEWAY_HAS_LIBMICROHTTPD=1)
    endif()
endif()

if(AIRY_HAS_LIBWEBSOCKETS)
    if(TARGET gateway_lib_obj)
        if(libwebsockets_FOUND)
            target_include_directories(gateway_lib_obj PUBLIC ${libwebsockets_INCLUDE_DIRS})
        elseif(LIBWEBSOCKETS_FOUND)
            target_include_directories(gateway_lib_obj PUBLIC ${LIBWEBSOCKETS_INCLUDE_DIRS})
        endif()
        target_compile_definitions(gateway_lib_obj PUBLIC GATEWAY_HAS_WS=1)
    endif()
endif()

# ==================== Gateway daemon 可执行文件 ====================
# 进程域分层：main.c 装配骨架/主循环，bootstrap 域承载启停策略
# （gw_boot：信号/协议装配/SD 公告/健康上报/拆除级联）、CLI 解析
# （gw_cli）、默认策略（gw_acl）、外部 MCP client 桥（gw_mcpclients）；
# 服务代码已纳入 airy_gateway_service 库。gw_mcpclients 为 POSIX-only
# （protocols 库 WIN32 恒裁剪 mcp_client_*，PROTOCOLS_ENABLE_MCP_TRANSPORT
# WIN32 恒 OFF），与 gw_boot.c 调用点门控对齐。
add_executable(gateway_d ${GATEWAY_D_SOURCES})
if(NOT WIN32)
    target_sources(gateway_d PRIVATE src/bootstrap/gw_mcpclients.c)
endif()

# 版本 SSoT：GATEWAY_VERSION 从 agentrt 根 VERSION 文件注入（gateway_internal.h
# 内 #define 仅作缺省回退）。gateway_lib_obj/airy_gateway_service 与本 daemon
# 均需注入——独立 gateway 模块的注入（gateway/CMakeLists.txt，PRIVATE）不会
# 传递到本目录目标，缺失注入时版本回退缺省值，曾导致 gateway_d
# /health 报告的版本与实际包版本不一致。
# 伞仓布局为 ../../VERSION，CI 独立检出的物化布局为 ../../agent-workload/VERSION。
set(GATEWAY_D_VERSION_FILE "")
foreach(_gw_d_ver_cand
        "${AIRY_VERSION_FILE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../agent-workload/VERSION")
    if("${GATEWAY_D_VERSION_FILE}" STREQUAL "" AND NOT "${_gw_d_ver_cand}" STREQUAL ""
       AND EXISTS "${_gw_d_ver_cand}")
        set(GATEWAY_D_VERSION_FILE "${_gw_d_ver_cand}")
    endif()
endforeach()
if(NOT "${GATEWAY_D_VERSION_FILE}" STREQUAL "")
    file(STRINGS "${GATEWAY_D_VERSION_FILE}" GATEWAY_VERSION_RAW LIMIT_COUNT 1)
    string(STRIP "${GATEWAY_VERSION_RAW}" GATEWAY_VERSION_RAW)
    if(GATEWAY_VERSION_RAW)
        target_compile_definitions(airy_gateway_service PRIVATE GATEWAY_VERSION="${GATEWAY_VERSION_RAW}")
        if(TARGET gateway_lib_obj)
            target_compile_definitions(gateway_lib_obj PUBLIC GATEWAY_VERSION="${GATEWAY_VERSION_RAW}")
        endif()
        target_compile_definitions(gateway_d PRIVATE GATEWAY_VERSION="${GATEWAY_VERSION_RAW}")
    endif()
endif()

if(AIRY_ENABLE_PROTOCOLS)
    target_compile_definitions(gateway_d PRIVATE AIRY_HAS_PROTOCOLS=1)
endif()

# ==================== 平台特定配置 ====================
if(WIN32)
    target_compile_definitions(gateway_d PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
    target_link_libraries(gateway_d PRIVATE
        ws2_32
        bcrypt
    )
elseif(UNIX)
    target_link_libraries(gateway_d PRIVATE
        Threads::Threads
        airy_platform_libs
    )
endif()

# ==================== 包含目录 ====================
target_include_directories(gateway_d PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
    ${GATEWAY_INCLUDE_DIR}
    ${GATEWAY_SRC_DIR}
    # src/gateway 分层后的裸名解析面（SSoT 清单，禁止此处再拼子目录）
    ${GATEWAY_COMMON_INCLUDE_DIRS}
    # 0.1.19 刀H：业务面头面（gateway_dispatch_handler.h 等）随产品件迁出
    ${GATEWAY_DISPATCH_SRC_DIR}/include
    ${GATEWAY_SRC_DIR}/utils
    ${SYSCALL_INCLUDE_DIR}
    ${COREKERN_INCLUDE_DIR}
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}/platform/include
    ${COMMONS_INCLUDE_DIR}/utils/error
    ${COMMONS_INCLUDE_DIR}/utils/logging
    # S-2 收敛 (2026-08-14): AIRY_LOG_* 权威宏源（logging.h 统一入口已引用）
    ${COMMONS_INCLUDE_DIR}/utils/observability
    ${COMMONS_INCLUDE_DIR}/utils/config_unified
    ${COMMONS_INCLUDE_DIR}/utils/memory
    ${COMMONS_INCLUDE_DIR}/utils/string
    ${COMMONS_INCLUDE_DIR}/utils/sync
    ${COMMONS_INCLUDE_DIR}/utils/cache
    ${COMMONS_INCLUDE_DIR}/utils/compat
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    ${PROTOCOLS_INCLUDE_DIR}
    ${PROTOCOLS_COMMON_INCLUDE_DIR}
    ${PROTOCOLS_MCP_DIR}/include
    ${CJSON_INCLUDE_DIRS}
)

if(AIRY_HAS_MICROHTTPD)
    target_compile_definitions(gateway_d PRIVATE GATEWAY_HAS_HTTP=1 GATEWAY_HAS_LIBMICROHTTPD=1)
endif()

if(AIRY_HAS_LIBWEBSOCKETS)
    target_compile_definitions(gateway_d PRIVATE GATEWAY_HAS_WS=1)
endif()

if(AIRY_HAS_HTTP2)
    target_compile_definitions(gateway_d PRIVATE GATEWAY_HAS_HTTP2=1)
endif()

# ==================== 链接库 ====================
# 链接策略说明：
#   LTO + ASan 组合下，链接器扫描静态库时使用 LTO 符号摘要，可能漏掉符号
#   （表现为 undefined reference to memory_alloc 等，但符号确实存在于 .a 中）。
#   根 CMakeLists.txt 已添加 -ffat-lto-objects，让 LTO 对象同时包含机器代码，
#   链接器可用传统符号表解析静态库。
#   架构约束 2026-08-25 "必须走 syscall": 链接 atoms/syscall（airy_syscall），
#   gateway 对 daemon 的派发经 airy_sys_svc_call() (SYS_SVC_CALL) 完成；
#   svc_dispatch.o 为本链路唯一拉取的 syscall 成员（其余 airy_sys_* 由
#   gateway_lib_obj 的 syscall_router_*.c 提供，避免重复符号）。
#   依赖方向自上而下（gateway_service -> syscall），单遍左到右解析即完备。
target_link_libraries(gateway_d PRIVATE
    airy_gateway_service
    airy_syscall
    Threads::Threads
)
# 业务面产品件只在装配根（本可执行目标）汇入：服务库零业务符号依赖，
# 机制核可独立链接；装配期 biz 缺席则整个 daemon 不装配（见文件头部探测）。
target_link_libraries(gateway_d PRIVATE airy_gateway_dispatch)
# 0.1.19 §254b: boot 接线 vault 策略单元（daemon_dome_init_pep/_cleanup 符号面）
target_link_libraries(gateway_d PRIVATE airy_security_dome)
if(AIRY_HAS_CJSON)
    target_link_libraries(gateway_d PRIVATE
        $<TARGET_OBJECTS:gateway_lib_obj>
    )
endif()

if(AIRY_HAS_MICROHTTPD)
    if(libmicrohttpd_FOUND)
        target_link_libraries(gateway_d PRIVATE microhttpd)
    elseif(MICROHTTPD_FOUND)
        target_link_libraries(gateway_d PRIVATE ${MICROHTTPD_LIBRARIES})
    endif()
endif()
if(AIRY_HAS_LIBWEBSOCKETS)
    # 自编译 lws 4.3.3 的 cmake config 导出 imported target
    # websockets_shared（无 websockets 目标），须优先命中，否则回退裸
    # 库名 -lwebsockets 会解析到系统 apt 版（libssl.so.1.1 崩溃链）
    if(TARGET websockets_shared)
        target_link_libraries(gateway_d PRIVATE websockets_shared)
    elseif(TARGET websockets)
        target_link_libraries(gateway_d PRIVATE websockets)
    elseif(LIBWEBSOCKETS_FOUND)
        target_link_libraries(gateway_d PRIVATE ${LIBWEBSOCKETS_LIBRARIES})
    endif()
endif()

# nghttp2 链接（HTTP/2 支持）：使用完整路径避免 -lnghttp2 找不到（系统仅有 .so.14）
if(AIRY_HAS_HTTP2 AND NGHTTP2_LIBRARY)
    target_link_libraries(gateway_d PRIVATE ${NGHTTP2_LIBRARY})
endif()

# ==================== 编译选项 ====================
if(NOT MSVC)
target_compile_options(gateway_d PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

# ==================== 安装 ====================
install(TARGETS gateway_d
    RUNTIME DESTINATION bin
)

install(FILES
    include/gateway_config.h
    include/gateway_service.h
    DESTINATION include/agentrt/daemons/gateway_d
)

# ==================== 测试 ====================
if(BUILD_TESTS)
    enable_testing()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        add_subdirectory(tests)
    endif()
endif()

# ==================== M1-1b 链接白名单 ====================
# "认知引擎只对 think_d 暴露服务面"：gateway 系目标禁链
# coreloopthree/cognition。实际链接经 airy_depgraph --links 校验
#（白名单路径由 airy_linkgate.cmake 单点定义）。
airy_linkgate_collect(airy_gateway_service)
airy_linkgate_collect(gateway_d)
