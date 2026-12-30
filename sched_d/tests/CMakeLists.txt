# Copyright (c) 2026 SPHARX. All Rights Reserved.

# 测试代码豁免 BAN 严格合规：测试允许使用裸 malloc/free/memset 等函数
add_compile_definitions(AIRY_COMPLIANCE_IMPL)
# Scheduler 服务测试构建文件


set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../commons)
set(ATOMIC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../atoms)
set(SYSCALL_INCLUDE_DIR ${ATOMIC_DIR}/syscall/include)
set(COREKERN_INCLUDE_DIR ${ATOMIC_DIR}/corekern/include)

set(SCHED_IMPL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_impl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_agent.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_score.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_task.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_worker.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/service/sched_service_state.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dag/sched_dag_impl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dag/sched_dag_engine.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dag/sched_dag_worker.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dag/sched_dag_parse.c
)

set(SCHED_TEST_SOURCES
    test_scheduler.c
    test_strategies.c
    test_feedback.c
    test_state.c
    test_dag.c
)

set(SCHED_TEST_EXTRA_SOURCES
    # test_dag.c 已按功能域拆分，需一并编译各域文件
    test_dag_core.c
    test_dag_failure.c
    test_dag_parallel.c
)

set(SCHED_COMMON_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${COMMONS_DIR}
    ${COMMONS_DIR}/platform/include
    ${COMMONS_DIR}/utils/error
    ${COMMONS_DIR}/utils/logging
    ${COMMONS_DIR}/utils/config_unified
    ${COMMONS_DIR}/utils/memory
    ${COMMONS_DIR}/utils/string
    ${COMMONS_DIR}/utils/sync
    ${COMMONS_DIR}/utils/cache
    ${COMMONS_DIR}/utils/compat
    ${SYSCALL_INCLUDE_DIR}
    ${COREKERN_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../common/include
    # DAG 并行派发（mac_framework 委派模式）：sched_service_impl.c 引用其头
    ${ATOMIC_DIR}/coreloopthree/include
)

foreach(TEST_SRC ${SCHED_TEST_SOURCES})
    get_filename_component(TEST_NAME ${TEST_SRC} NAME_WE)

    set(EXTRA_SOURCES "")
    if(TEST_SRC STREQUAL "test_dag.c")
        set(EXTRA_SOURCES ${SCHED_TEST_EXTRA_SOURCES})
    endif()

    add_executable(test_sched_${TEST_NAME} ${TEST_SRC} ${EXTRA_SOURCES} ${SCHED_IMPL_SOURCES})

    target_include_directories(test_sched_${TEST_NAME} PRIVATE ${SCHED_COMMON_INCLUDES})

    target_link_libraries(test_sched_${TEST_NAME} PRIVATE
        svc_common
        airy_common
        airy_coreloopthree
        Threads::Threads
        airy_platform_libs
    )

    target_compile_options(test_sched_${TEST_NAME} PRIVATE
        -Wall
        -Wextra
        -Wno-unused-function
    )

    add_test(NAME sched_d_${TEST_NAME} COMMAND test_sched_${TEST_NAME})
    set_tests_properties(sched_d_${TEST_NAME} PROPERTIES
        ENVIRONMENT "AIRY_SCHED_STATE_FILE=${CMAKE_CURRENT_BINARY_DIR}/${TEST_NAME}.state")
endforeach()

# 白盒回退用例：测试文件直接包含 sched_dag_engine.c 以调用静态 node_backoff，
# 因此实现源列表需剔除该文件，避免符号重复。
set(SCHED_IMPL_NO_ENGINE ${SCHED_IMPL_SOURCES})
list(REMOVE_ITEM SCHED_IMPL_NO_ENGINE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dag/sched_dag_engine.c)

add_executable(test_sched_backoff test_backoff.c ${SCHED_IMPL_NO_ENGINE})
target_include_directories(test_sched_backoff PRIVATE ${SCHED_COMMON_INCLUDES})
target_link_libraries(test_sched_backoff PRIVATE
    svc_common
    airy_common
    airy_coreloopthree
    Threads::Threads
    airy_platform_libs
)
target_compile_options(test_sched_backoff PRIVATE
    -Wall
    -Wextra
    -Wno-unused-function
)
add_test(NAME sched_d_test_backoff COMMAND test_sched_backoff)

# P1-14 白盒：只编译 dispatch 单元，链接器 --wrap 注入墙钟跳变，
# 验证派发预算只认单调时钟（修复前该用例在回拨/前跳下返回 0）。
add_executable(test_sched_dispatch_clock
    test_dispatch_clock.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/dispatch/sched_dispatch.c
)
target_include_directories(test_sched_dispatch_clock PRIVATE ${SCHED_COMMON_INCLUDES})
target_link_libraries(test_sched_dispatch_clock PRIVATE
    svc_common
    airy_common
    Threads::Threads
    airy_platform_libs
)
if(APPLE)
    # Apple ld 没有 --wrap：改由测试 TU 直接提供同名强符号完成同样的注入。
    target_compile_definitions(test_sched_dispatch_clock PRIVATE SCHED_CLOCK_DIRECT_OVERRIDE)
else()
    target_link_options(test_sched_dispatch_clock PRIVATE -Wl,--wrap=airy_time_wall_ms)
endif()
target_compile_options(test_sched_dispatch_clock PRIVATE
    -Wall
    -Wextra
    -Wno-unused-function
)
add_test(NAME sched_d_test_dispatch_clock COMMAND test_sched_dispatch_clock)

enable_testing()
