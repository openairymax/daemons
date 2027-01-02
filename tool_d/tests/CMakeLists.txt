# Copyright (c) 2026 SPHARX. All Rights Reserved.

# 测试代码豁免 BAN 严格合规：测试允许使用裸 malloc/free/memset 等函数
add_compile_definitions(AIRY_COMPLIANCE_IMPL)
# Tool 服务单元测试构建文件 (TeamC)


set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../commons)
set(ATOMIC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../atoms)
set(SYSCALL_INCLUDE_DIR ${ATOMIC_DIR}/syscall/include)
set(COREKERN_INCLUDE_DIR ${ATOMIC_DIR}/corekern/include)

set(TOOL_IMPL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/service_builtin.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/service_execute.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/cache.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/executor.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/executor_observe.c
    # R1-a: 执行面专用有界 worker 池（隔离 RPC 共享池）
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/executor_pool.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/validator.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/registry.c
    # D8 (0.1.19): 工具可用性视图
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/tool_avail.c
    # N2 (0.1.19): 工具契约边车
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/tool_contract.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/approval/gate.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/approval/tool_approval.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/approval/safety_guard_bridge.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_shell.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_shell_win.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_fs.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_fs_dir.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_fs_glob.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_fs_grep.c
    # 网络内置工具按域拆分：抓取 / 搜索 / SSRF 守卫 / 逐跳重定向校验的共用 GET
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_net_fetch.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_net_search.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_net_parse.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_net_guard.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_net_http.c
    # 0.1.21 归位：网络通信族随 builtin_net 迁入 tool_d
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net/network_common.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net/network_io.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net/network_http.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net/network_pool.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net/network_dns.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_git.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_maths.c
    # 会话内自制工具（tool_create）：脚本落盘 + 运行期登记/替换
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_toolmake.c
    # C-22 特权执行通道：白名单 + 参数校验 + 审计
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_priv.c
    # C-26 环境可行性预检 / C-27 第三方二进制兼容归因
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_envcheck.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/builtin/builtin_compat.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/sandbox/os_sandbox.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/sandbox/os_sandbox_rlimit.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/sandbox/os_sandbox_linux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/sandbox/os_sandbox_mac.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/sandbox/os_sandbox_win.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/approval/tool_interactive_approval.c
    # 0.1.9 M4：plugin_d → tool_d 整编——插件执行域源随迁测试
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/plugin/plugin_service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/plugin/plugin_discovery.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/plugin/plugin_permission.c
    # 技能机制服务面（skill.* RPC 登记 + syscall 机制往返测试）
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/skill_rpc.c
    # C-11 作业句柄：状态机 / 后台执行 / 落盘恢复
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/job/tool_job.c
    # C-11 作业落盘域：槽位分配 / 历史记录读写 / wire JSON
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/job/tool_job_store.c
    # D-9 审计留痕：风险分级 / 参数脱敏 / 输出摘要 / 沙箱标记
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/job/tool_audit.c
    # C-17 完成判据复核器：只读取证（cmd/file/service/rpc）
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/verify/tool_verify.c
    # B4-12: RPC 调用端点身份判定
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/tool_rpc_auth.c
)

set(TOOL_TEST_SOURCES
    test_service.c
    test_cache.c
    test_executor.c
    # C-2: 失败语义注入（退出非 0 / 超时 / 空输出 / 部分输出 / 审批拒绝）
    test_result_semantics.c
    # C-22: 特权执行通道（白名单/参数越权/开关/非 root 拒绝/审计落盘）
    test_priv_exec.c
    # C-26: 环境可行性预检（开关/探针/命令存在性/七类标记/不误判）
    test_envcheck.c
    # C-27: 第三方二进制兼容归因（ELF 与 LSM 标记/126-127/日志缺失）
    test_compat.c
    # C-24: shell 执行语义（set -e + pipefail / 退出码透传 / shell_strict 回退）
    test_shell_strict.c
    # R1-a: 执行面隔离池（并发互不影响 / CANCELED / 背压 BUSY）
    test_executor_pool.c
    test_validator.c
    test_registry.c
    # D8 (0.1.19): 工具可用性视图（依赖可达联动 / fail-open / 掉线摘除）
    test_tool_avail.c
    # N2 (0.1.19): 工具契约（x-airy 五字段 / 未知工具不伪造 / 依赖同源）
    test_tool_contract.c
    test_sandbox_integration.c
    test_fs_e2e.c
    # C-L05 (0.1.19): SafetyGuard 桥接六 guard 通过/拒绝与计数语义
    test_safety_guard.c
    # 0.1.9 M4：plugin_d → tool_d 整编——插件测试随迁
    test_plugin_permission.c
    # 技能机制服务面（skill.* RPC 登记 + syscall 机制往返）
    test_skill_rpc.c
    # C-11: 作业句柄核心状态机（提交/轮询/取消/夹取/JSON）
    test_tool_job.c
    # D-9: 审计留痕（风险分级/参数脱敏/输出摘要/沙箱标记）
    test_tool_audit.c
    # C-17: 完成判据复核（四类判据正负例 / 入口防御 / 只读白名单）
    test_verify.c
    # 网络通信（连接/HTTP/连接池/DNS）：随实现迁入 tool_d
    test_net.c
    # S-P1-07: SSRF 主机策略（私网/链路本地/元数据/非规范数字形态）
    test_net_guard.c
    # S-P1-06: 可配置 provider 配置读取与 JSON 结果解析
    test_web_search.c
    # B4-01: fs_read 截断边界与 1MB 标记写界
    test_fs_bounds.c
    # B6-04: 插件卸载延后释放句柄
    test_plugin_ref.c
    # B5-04: 审批等待取消与析构安全
    test_approval.c
    # B4-12: RPC 调用端点身份（external 仅认可 gateway 签名凭据）
    test_rpc_auth.c
)
# os_sandbox 的 Linux 用例依赖 Landlock/seccomp/unshare/mount 等内核接口；
# macOS 与 Windows 各有独立的机制验收用例（seatbelt / job object）。
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND TOOL_TEST_SOURCES test_os_sandbox.c)
elseif(APPLE)
    list(APPEND TOOL_TEST_SOURCES test_os_sandbox_mac.c)
elseif(WIN32)
    list(APPEND TOOL_TEST_SOURCES test_os_sandbox_win.c)
endif()

# C-6/R1-a: 有界池端到端验收经 tool_service_execute 全链，慢会话依赖
# POSIX shell 的 sleep 命令，Windows（cmd.exe）不适用。
if(UNIX)
    list(APPEND TOOL_TEST_SOURCES test_pool_e2e.c)
    # C-11: 作业句柄端到端（真实 shell_run 子进程 + 落盘/超时/取消）
    list(APPEND TOOL_TEST_SOURCES test_job_e2e.c)
    # S-P2-02: 插件发现容量自检——需 130 级目录树夹具，Windows 腿不适用
    list(APPEND TOOL_TEST_SOURCES test_plugin_discovery.c)
endif()

set(TOOL_COMMON_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/net
    ${COMMONS_DIR}
    ${COMMONS_DIR}/include
    # 测试框架与 network 同源：框架仍是 commons 测试基建
    ${COMMONS_DIR}/tests/utils
    ${COMMONS_DIR}/platform/include
    ${COMMONS_DIR}/utils/error
    ${COMMONS_DIR}/utils/logging
    ${COMMONS_DIR}/utils/config_unified
    ${COMMONS_DIR}/utils/memory
    ${COMMONS_DIR}/utils/string
    ${COMMONS_DIR}/utils/sync
    ${COMMONS_DIR}/utils/cache
    ${COMMONS_DIR}/utils/compat
    ${COMMONS_DIR}/utils/ipc
    ${SYSCALL_INCLUDE_DIR}
    ${COREKERN_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../common/include
    ${CUPOLAS_SRC_DIR}/include
    ${CUPOLAS_SRC_DIR}/src/guards
)

foreach(TEST_SRC ${TOOL_TEST_SOURCES})
    get_filename_component(TEST_NAME ${TEST_SRC} NAME_WE)

    add_executable(test_tool_${TEST_NAME} ${TEST_SRC} ${TOOL_IMPL_SOURCES})

    target_include_directories(test_tool_${TEST_NAME} PRIVATE ${TOOL_COMMON_INCLUDES})

    # P3.18 (ACC-DT27): executor.c 调用 sandbox API（airy_sandbox_*），
    # 需链接 airy_syscall。airy_syscall PUBLIC 依赖 airy_coreloopthree，
    # 后者引用 cognition/llm_service/checkpoint/hook 等符号，需完整传递依赖。
    # 仿照 test_syscall_extended 配置，但不链接 airy_tool_service（避免与
    # TOOL_IMPL_SOURCES 中的 executor.c/service.c 等重复符号）。
    # 库序即成员级 DAG 拓扑序，单遍左到右解析完备；
    # cognition<->coreloopthree 静态库环由 cognition 目标的显式声明托管。
    target_link_libraries(test_tool_${TEST_NAME} PRIVATE
        svc_common
        cupolas
        airy_syscall
        airy_coreloopthree
        airy_cognition
        airy_core
        airy_memory
        airy_atoms
        airy_common
        airy_llm_service
        Threads::Threads
        airy_platform_libs
    )

    # cJSON found by root CMakeLists.txt (AIRY_HAS_CJSON)
    if(AIRY_HAS_CJSON)
        target_link_libraries(test_tool_${TEST_NAME} PRIVATE cjson)
    endif()

    target_compile_options(test_tool_${TEST_NAME} PRIVATE -Wall -Wextra -g -Wno-unused-function)

    # C-L05: 启用 Cupolas SafetyGuard V2 API
    target_compile_definitions(test_tool_${TEST_NAME} PRIVATE
        AIRY_ENABLE_V2_API=1
    )

    add_test(NAME tool_d_${TEST_NAME} COMMAND test_tool_${TEST_NAME}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()

enable_testing()
