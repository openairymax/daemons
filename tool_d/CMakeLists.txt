# Copyright (c) 2026 SPHARX. All Rights Reserved.
# Tool 服务构建文件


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

# ==================== Tool 服务静态库 ====================
# 提取 service/registry/executor/validator/cache/tool_approval/safety_guard_bridge
# 为独立静态库，供 tool_d 可执行文件、atoms/coreloopthree
# 测试和集成测试共用，消除桩函数依赖。
# 排除 main.c（含 main()）与 daemon 策略/装配源（svc.c / tool_rpc.c）。
# service.c 按单一职责拆分（2026-08-27）：
#   service.c            生命周期/注册表/统计/资源释放/交互审批域
#   service_builtin.c    builtin 工具注册 + AIRY_AGENT_ACL 预授权域
#   service_execute.c    工具执行域（同步/流式 + 缓存）
set(TOOL_SERVICE_SOURCES
    src/rpc/service.c
    src/rpc/service_builtin.c
    src/rpc/service_execute.c
    src/core/registry.c
    # D8 (0.1.19): 工具可用性视图——依赖 daemon 可达性联动，暴露前过滤
    src/core/tool_avail.c
    # N2 (0.1.19): 工具契约边车——list_tools 的 x-airy 投影
    src/core/tool_contract.c
    src/core/executor.c
    src/core/executor_observe.c
    # R1-a: 执行面专用有界 worker 池（隔离 RPC 共享池）
    src/core/executor_pool.c
    src/core/validator.c
    src/core/cache.c
    # R3 (0.1.19): 审批域内聚 approval/，gate 为执行面唯一入口
    src/approval/gate.c
    src/approval/tool_approval.c
    src/approval/safety_guard_bridge.c
    src/builtin/builtin.c
    src/builtin/builtin_shell.c
    src/builtin/builtin_shell_win.c
    src/builtin/builtin_fs.c
    src/builtin/builtin_fs_dir.c
    src/builtin/builtin_fs_glob.c
    src/builtin/builtin_fs_grep.c
    # 网络内置工具按域拆分：抓取 / 搜索 / SSRF 守卫 / 逐跳重定向校验的共用 GET
    src/builtin/builtin_net_fetch.c
    src/builtin/builtin_net_search.c
    src/builtin/builtin_net_parse.c
    src/builtin/builtin_net_guard.c
    src/builtin/builtin_net_http.c
    # 0.1.21 归位：网络通信族自 commons 迁入，唯一消费者是 builtin_net
    src/net/network_common.c
    # 0.1.21 G24：收发 IO 与超时设置域自 network_common 拆出
    src/net/network_io.c
    src/net/network_http.c
    src/net/network_pool.c
    src/net/network_dns.c
    src/builtin/builtin_git.c
    src/builtin/builtin_maths.c
    # 会话内自制工具：脚本落盘 + 注册表登记（tool_create meta 工具）
    src/builtin/builtin_toolmake.c
    # C-22 特权执行通道：白名单 + 参数校验 + 审计 + 出沙箱执行
    src/builtin/builtin_priv.c
    # C-26 环境可行性预检 / C-27 第三方二进制兼容归因（失败路径只读归因）
    src/builtin/builtin_envcheck.c
    src/builtin/builtin_compat.c
    src/approval/tool_interactive_approval.c
    src/sandbox/os_sandbox.c
    src/sandbox/os_sandbox_rlimit.c
    src/sandbox/os_sandbox_linux.c
    src/sandbox/os_sandbox_mac.c
    src/sandbox/os_sandbox_win.c
    # plugin_d → tool_d 整编——插件 dlopen 引擎随迁
    src/plugin/plugin_service.c
    src/plugin/plugin_query.c
    src/plugin/plugin_discovery.c
    src/plugin/plugin_permission.c
    # 注入 atoms 侧 tool ops 抽象表（服务实现在本库，表存储在 airy_tool_ops）
    src/rpc/daemon_tool_ops_bootstrap.c
    # 技能机制服务面：syscall airy_sys_skill_* 的 skill.* RPC 登记
    src/rpc/skill_rpc.c
    # C-11 长任务作业句柄：内存状态机 / 后台执行 / 落盘恢复
    src/job/tool_job.c
    # C-11 作业落盘域：槽位分配 / 历史记录读写 / wire JSON（与核心分离）
    src/job/tool_job_store.c
    # D-9 审计留痕：风险分级 / 参数脱敏 / 输出摘要 / 沙箱标记
    src/job/tool_audit.c
    # C-17 完成判据复核：tool.verify 只读实现（cmd/file/service/rpc）
    src/verify/tool_verify.c
)

add_library(airy_tool_service STATIC ${TOOL_SERVICE_SOURCES})

# 平台特定配置
if(WIN32)
    target_compile_definitions(airy_tool_service PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
elseif(UNIX)
    target_compile_definitions(airy_tool_service PRIVATE
        AIRY_PLATFORM_LINUX=1
        _GNU_SOURCE
    )
endif()

# 包含目录 - 兼容层和 commons
# 内部头仅自用：src 区不对外传播（0.1.19 F4 收敛）
target_include_directories(airy_tool_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/net
)

target_include_directories(airy_tool_service PUBLIC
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
    # Cupolas SafetyGuard 头文件路径
    ${CUPOLAS_SRC_DIR}/include
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    # sandbox 公共 API（airy_sandbox.h）和 syscall 号（syscalls.h）
    ${CMAKE_CURRENT_SOURCE_DIR}/../../atoms/syscall/include
)

target_include_directories(airy_tool_service PRIVATE
    ${CJSON_INCLUDE_DIRS}
    # B16-S0：跨 daemon 头依赖显式化（svc_common 不再代传 llm_d/include）
    ${CMAKE_CURRENT_SOURCE_DIR}/../llm_d/include
    # N-3：内置网络工具改用 providers 进程内传输（provider_http_hop_get）
    ${CMAKE_CURRENT_SOURCE_DIR}/../providers/include
    ${CURL_INCLUDE_DIRS}
    ${LIBCURL_INCLUDE_DIRS}
)

# 链接库：svc_common 提供 daemon 公共层，cupolas 提供 SafetyGuard
# airy_syscall 提供 sandbox 公共 API（airy_sandbox_invoke 等）
# 依赖链：airy_tool_service → airy_syscall → airy_coreloopthree → airy_core
# 无循环依赖（coreloopthree 不链接 tool_service，仅 include 头文件）
target_link_libraries(airy_tool_service PUBLIC svc_common cupolas airy_syscall)

# N-3：内置网络工具改走 providers 进程内 libcurl（provider_http_hop_get）。
# 静态库的 PRIVATE 依赖以 LINK_ONLY 传播到最终可执行文件，使各消费者在
# 单遍库序下也能解析该符号（llm_service 在库序中先于 tool_service）。
target_link_libraries(airy_tool_service PRIVATE airy_llm_transport)

# daemon_tool_ops_bootstrap 注入 atoms 侧 tool ops 抽象表。
# ops 存储（are_ops_set/get_tool）在独立小库 airy_tool_ops 中，而非
# airy_tool_service 自身——否则 atoms 侧消费 are_ops_get_tool 时需反向链接
# airy_tool_service，构成 AIRY-02/IRON-6 违规。PRIVATE 链接保证最终可执行
# 文件链接行含该归档；接口 include（airy_tool_ops.h）由 svc_common PUBLIC
# 传递的 atoms/coreloopthree/include 提供。
target_link_libraries(airy_tool_service PRIVATE airy_tool_ops)

if(AIRY_HAS_CJSON)
    if(cJSON_FOUND)
        target_link_libraries(airy_tool_service PUBLIC cjson)
    elseif(CJSON_FOUND AND CJSON_LIBRARIES)
        target_link_libraries(airy_tool_service PUBLIC ${CJSON_LIBRARIES})
    endif()
endif()

if(UNIX)
    target_link_libraries(airy_tool_service PUBLIC Threads::Threads airy_platform_libs)
endif()

# 编译选项
if(NOT MSVC)
target_compile_options(airy_tool_service PRIVATE
    -Wall -Wextra -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

# 启用 Cupolas SafetyGuard V2 API
target_compile_definitions(airy_tool_service PRIVATE AIRY_ENABLE_V2_API=1)

# ==================== Tool daemon 可执行文件 ====================
# gen5 SSoT 装配（.manifest → modules/sources.cmake）：入口 main.c /
# 端点策略 svc.c 由 daemon_gen.py 生成；RPC 方法域 tool_rpc.c 与插件
# RPC 方法面 plugin_rpc.c 为手写业务源。服务域多源单独编译为
# airy_tool_service 静态库（上方），不入 ${TOOL_D_SOURCES}，避免重复编译。
include(${CMAKE_CURRENT_SOURCE_DIR}/modules/sources.cmake)

add_executable(tool_d ${TOOL_D_SOURCES})

if(WIN32)
    target_compile_definitions(tool_d PRIVATE
        AIRY_PLATFORM_WINDOWS=1
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
    target_link_libraries(tool_d PRIVATE airy_common ws2_32 bcrypt)
elseif(UNIX)
    target_link_libraries(tool_d PRIVATE airy_common Threads::Threads airy_platform_libs)
    # dlopen 插件加载：GNU/Linux libdl（glibc≥2.34 并入 libc）；macOS
    # dlopen 在 libSystem，CMAKE_DL_LIBS 自动为空
    target_link_libraries(tool_d PRIVATE ${CMAKE_DL_LIBS})
endif()

target_include_directories(tool_d PRIVATE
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
    ${CUPOLAS_SRC_DIR}/include
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    ${CJSON_INCLUDE_DIRS}
)

# 依赖拓扑序（成员级 DAG，单遍左到右解析完备，无需 whole-archive）：
# cognition/engine.o -> coreloopthree（hook/config/gccp）-> llm_service；
# gccp.o -> llm_service/llm_service_complete；tool_service -> syscall 链。
# airy_cognition/airy_core/airy_memory 不经本目标直链：tool_d 自身对象零符号
# 需求，三库均由 tool_d 直链的 airy_coreloopthree PUBLIC 传播覆盖。
target_link_libraries(tool_d PRIVATE
    airy_tool_service
    airy_coreloopthree
    airy_llm_service
    airy_atoms
    airy_common
    Threads::Threads
    airy_platform_libs
)
# 0.1.19 §254b: boot 接线 vault 策略单元（daemon_dome_init_pep/_cleanup 符号面）
target_link_libraries(tool_d PRIVATE airy_security_dome)

if(NOT MSVC)
target_compile_options(tool_d PRIVATE
    -Wall -Wextra -Wpedantic
    -Werror=implicit-function-declaration
    -Werror=return-type
    $<$<CONFIG:Debug>:-g -O0>
    $<$<CONFIG:Release>:-O3 -DNDEBUG>
)
endif()

target_compile_definitions(tool_d PRIVATE AIRY_ENABLE_V2_API=1)

# 测试支持
if(BUILD_TESTS)
    enable_testing()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        add_subdirectory(tests)
    endif()
endif()

# 安装规则
install(TARGETS tool_d DESTINATION bin)
