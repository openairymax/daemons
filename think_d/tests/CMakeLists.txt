# Copyright (c) 2026 SPHARX. All Rights Reserved.
# think_d 测试构建文件：GCCP 两段式交互闭环（P-A）等

# 测试代码豁免 BAN 严格合规：测试允许使用裸 malloc/free/memset 等函数
add_compile_definitions(AIRY_COMPLIANCE_IMPL)

set(DAEMON_COMMON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../common)
set(DAEMON_COMMON_INCLUDE_DIR ${DAEMON_COMMON_DIR}/include)

set(COMMONS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../commons)
set(COMMONS_INCLUDE_DIR ${COMMONS_DIR})

set(ATOMS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../atoms)
set(CORELOOPTHREE_DIR ${ATOMS_DIR}/coreloopthree)

# 测试装配单一真相源：include/link 面在此一处声明，逐测试只给源文件与
# 需要额外注入的定义。
function(think_add_test TEST_SRC)
    get_filename_component(TEST_NAME ${TEST_SRC} NAME_WE)

    add_executable(test_think_${TEST_NAME} ${TEST_SRC})

    if(ARGC GREATER 1)
        target_compile_definitions(test_think_${TEST_NAME} PRIVATE ${ARGN})
    endif()

    target_include_directories(test_think_${TEST_NAME} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/review
        ${DAEMON_COMMON_INCLUDE_DIR}
        ${COMMONS_INCLUDE_DIR}
        ${COMMONS_INCLUDE_DIR}/platform/include
        ${COMMONS_INCLUDE_DIR}/utils/error
        ${COMMONS_INCLUDE_DIR}/utils/logging
        ${COMMONS_INCLUDE_DIR}/utils/memory
        ${COMMONS_INCLUDE_DIR}/utils/string
        ${COMMONS_INCLUDE_DIR}/utils/sync
        ${COMMONS_INCLUDE_DIR}/utils/ipc
        ${CORELOOPTHREE_DIR}/include
        ${CJSON_INCLUDE_DIRS}
    )

    target_link_libraries(test_think_${TEST_NAME} PRIVATE
        airy_think_service
        airy_common
        Threads::Threads
        airy_platform_libs
    )

    if(AIRY_HAS_CJSON)
        target_link_libraries(test_think_${TEST_NAME} PRIVATE cjson)
    endif()

    # 与 think_d 主目标一致：库序即成员级 DAG 拓扑序，单遍左到右解析
    # 完备；cognition<->coreloopthree 静态库环由 cognition 目标的显式
    # 声明托管。
    target_link_libraries(test_think_${TEST_NAME} PRIVATE
        airy_coreloopthree
        airy_cognition
        airy_llm_service
        airy_tool_service
    )

    target_compile_options(test_think_${TEST_NAME} PRIVATE
        -Wall -Wextra -g -Wno-unused-function
    )

    add_test(NAME think_d_${TEST_NAME} COMMAND test_think_${TEST_NAME}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endfunction()

# M5-4：两段式 GCCP 是 cognition 策略能力的集成面——策略库缺席
# （BUILD_COGNITION_STRATEGY=OFF）时机制核静默旁路 GCCP，本测试语义
# 不成立，不注册（与 think_d svc.c 注表面同一 TARGET 判据）。
if(TARGET airy_cognition_strategy)
    # 与 svc.c 同判据：测试 harness 扮演 daemon 挂载 GCCP 策略注表面
    think_add_test(test_think_gccp_twopass.c AIRY_HAS_COGNITION_STRATEGY=1)

    # 0.1.21 O-48/O-49（P1）：think_d 生产装配路径的检查点使能 + 读回
    # 恢复回归——TC/MC/plan 挂载判据与上同。
    think_add_test(test_checkpoint.c AIRY_HAS_COGNITION_STRATEGY=1)
endif()

# 0.1.20 W4：演化观测面纯函数测试，不依赖策略库挂载。
think_add_test(test_think_evolve_map.c)

# 0.1.21 C-4：双思考 B 侧 schema 校验与正文读取黄金集。
think_add_test(test_review_schema.c)

# 0.1.21 R16：执行中复核整链由本 daemon 承载（pipeline 档回归）。
# review_svc.c 属生成的装配清单（modules/sources.cmake，编入 think_d），
# 测试直接编入同一源复现 daemon 内整链；仅此处补其私有头路径。
think_add_test(test_review_pipe.c)
target_sources(test_think_test_review_pipe PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/review/review_svc.c
)
target_include_directories(test_think_test_review_pipe PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../llm_d/include
    ${CJSON_INCLUDE_DIRS}
)

enable_testing()
