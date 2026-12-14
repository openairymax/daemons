# Copyright (c) 2026 SPHARX. All Rights Reserved.

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(MATHS_TEST_SOURCES
    test_maths_service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/maths_service.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/maths_stats.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/expr/expr_eval.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/expr/maths_funcs.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/backend/python_backend.c
)

add_executable(test_maths_service ${MATHS_TEST_SOURCES})

set(DAEMON_COMMON_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../common/include)
set(COMMONS_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../commons)

target_include_directories(test_maths_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${DAEMON_COMMON_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}
    ${COMMONS_INCLUDE_DIR}/platform/include
    ${COMMONS_INCLUDE_DIR}/utils/error
    ${COMMONS_INCLUDE_DIR}/utils/logging
    ${COMMONS_INCLUDE_DIR}/utils/memory
    ${COMMONS_INCLUDE_DIR}/utils/string
    ${COMMONS_INCLUDE_DIR}/utils/sync
    ${COMMONS_INCLUDE_DIR}/utils/ipc
    ${COMMONS_INCLUDE_DIR}/utils/compat
)

target_link_libraries(test_maths_service PRIVATE
    svc_common
    Threads::Threads
    m
)

# 域层直测使用 cJSON（rpc_call 的 params/result），与 tool_d 等测试同模式
if(AIRY_HAS_CJSON)
    target_link_libraries(test_maths_service PRIVATE cjson)
endif()

target_compile_options(test_maths_service PRIVATE
    -Wall
    -Wextra
)

add_test(NAME test_maths_service COMMAND test_maths_service)
