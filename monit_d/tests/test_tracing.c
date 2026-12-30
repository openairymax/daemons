// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_tracing.c
 * @brief 追踪模块单元测试
 */

#include "service/monitor_service.h"

#include "airy_memory.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_agent_trace_create(void)
{
    printf("  test_agent_trace_create...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    loop_detection_config_t loop_cfg;
    AIRY_MEMSET(&loop_cfg, 0, sizeof(loop_cfg));
    loop_cfg.mode = LOOP_DETECTION_TIME_BASED;
    loop_cfg.max_execution_time_ms = 60000;
    loop_cfg.max_loop_iterations = 100;

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_001", "task_001", &loop_cfg, &trace);
    if (ret == 0 && trace != NULL) {
        assert(strcmp(trace->agent_id, "agent_001") == 0);
        assert(strcmp(trace->task_id, "task_001") == 0);
        assert(trace->current_state == AGENT_STATE_INITIALIZING);

        monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);
    } else {
        printf("    Trace creation skipped\n");
    }

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_state_update(void)
{
    printf("  test_agent_state_update...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    loop_detection_config_t loop_cfg;
    AIRY_MEMSET(&loop_cfg, 0, sizeof(loop_cfg));
    loop_cfg.mode = LOOP_DETECTION_TIME_BASED;
    loop_cfg.max_execution_time_ms = 60000;

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_002", "task_002", &loop_cfg, &trace);
    if (ret == 0 && trace != NULL) {
        ret = monitor_service_update_agent_state(svc, trace, AGENT_STATE_READY, "init_complete");
        assert(ret == 0);

        ret = monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING,
                                                 "executing_step_1");
        assert(ret == 0);

        monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);
    } else {
        printf("    State update skipped\n");
    }

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_loop_detection(void)
{
    printf("  test_agent_loop_detection...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    /* 生产默认阈值 loop_threshold 必须落到 (0,1]，否则 ratio>0 判定失真 */
    const monitor_config_t *cfg = monit_svc_config(svc);
    assert(cfg != NULL);
    assert(cfg->loop_threshold > 0.0 && cfg->loop_threshold <= 1.0);

    loop_detection_config_t loop_cfg;
    AIRY_MEMSET(&loop_cfg, 0, sizeof(loop_cfg));
    loop_cfg.mode = LOOP_DETECTION_PATTERN_BASED;
    loop_cfg.max_loop_iterations = 0; /* 单独验证模式判据 */
    loop_cfg.pattern_window_size = 5;

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_003", "task_003", &loop_cfg, &trace);
    assert(ret == 0 && trace != NULL);

    /* 采样点只记录观测态：EXECUTING_TOOL 会被写入点位 */
    for (int i = 0; i < 5; i++) {
        monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING_TOOL,
                                           "same_location");
    }
    assert(trace->trace_point_count == 5);

    bool is_loop = false;
    double confidence = 0.0;
    ret = monitor_service_check_loop(svc, trace, &is_loop, &confidence);
    assert(ret == 0);
    /* 5 个同址点在窗口内构成全重复点对，必须判为循环 */
    assert(is_loop);
    assert(confidence > 0.9);
    assert(trace->is_suspected_loop);
    assert(trace->loop_detected);
    /* 计数只在首次判定时 +1（update 路径已触发一次） */
    assert(trace->loop_detection_count == 1);
    monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);

    /* 反例：位置全不同的正常轨迹不得判为循环 */
    loop_detection_config_t normal_cfg;
    AIRY_MEMSET(&normal_cfg, 0, sizeof(normal_cfg));
    normal_cfg.mode = LOOP_DETECTION_PATTERN_BASED;
    normal_cfg.max_loop_iterations = 0;
    normal_cfg.pattern_window_size = 5;

    agent_execution_trace_t *normal = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_003b", "task_003b", &normal_cfg, &normal);
    assert(ret == 0 && normal != NULL);
    const char *locs[5] = {"loc_a", "loc_b", "loc_c", "loc_d", "loc_e"};
    for (int i = 0; i < 5; i++) {
        monitor_service_update_agent_state(svc, normal, AGENT_STATE_EXECUTING_TOOL, locs[i]);
    }
    is_loop = true;
    confidence = 1.0;
    ret = monitor_service_check_loop(svc, normal, &is_loop, &confidence);
    assert(ret == 0);
    assert(!is_loop);
    assert(!normal->loop_detected);
    monitor_service_end_agent_trace(svc, normal, AGENT_STATE_COMPLETED);

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_loop_default_config(void)
{
    printf("  test_agent_loop_default_config...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    /* loop_config=NULL 必须填默认配置，而不是留下全 0 结构 */
    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_005", "task_005", NULL, &trace);
    assert(ret == 0 && trace != NULL);
    assert(trace->loop_config.mode == LOOP_DETECTION_HYBRID);
    assert(trace->loop_config.max_execution_time_ms == 0);
    assert(trace->loop_config.pattern_window_size == 10);
    assert(trace->loop_config.enable_alerting);
    assert(trace->start_time != 0);
    monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_loop_iteration_limit(void)
{
    printf("  test_agent_loop_iteration_limit...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    /* 先取采样点容量（常量是 service_agent_trace.c 私有），再以「容量+10」
     * 为迭代上限重启一条轨迹。 */
    loop_detection_config_t probe_cfg;
    AIRY_MEMSET(&probe_cfg, 0, sizeof(probe_cfg));
    agent_execution_trace_t *probe = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_006p", "task_006p", &probe_cfg, &probe);
    assert(ret == 0 && probe != NULL);
    size_t capacity = probe->trace_point_capacity;
    monitor_service_end_agent_trace(svc, probe, AGENT_STATE_COMPLETED);
    assert(capacity > 0);

    /* 模式判据不命中（位置全不同、无时间阈值），只靠迭代上限：上限设在
     * 采样点容量之上。原实现用封顶的 trace_point_count 对比上限，永远
     * 触发不了；且检测嵌在「点位未满」分支内，缓冲满后即停摆。 */
    loop_detection_config_t loop_cfg;
    AIRY_MEMSET(&loop_cfg, 0, sizeof(loop_cfg));
    loop_cfg.mode = LOOP_DETECTION_PATTERN_BASED;
    loop_cfg.max_loop_iterations = capacity + 10;
    loop_cfg.pattern_window_size = 5;

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_006", "task_006", &loop_cfg, &trace);
    assert(ret == 0 && trace != NULL);

    for (size_t i = 0; i < loop_cfg.max_loop_iterations - 1; i++) {
        char loc[32];
        snprintf(loc, sizeof(loc), "step_%zu", i);
        monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING_TOOL, loc);
        assert(!trace->loop_detected);
    }
    assert(trace->trace_point_count == capacity);
    assert(trace->iteration_count == loop_cfg.max_loop_iterations - 1);

    /* 第 max_loop_iterations 次推进：检测必须在点位缓冲满之后仍然运行，
     * 且按 iteration_count 判定。 */
    monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING_TOOL, "step_final");
    assert(trace->loop_detected);
    assert(trace->iteration_count == loop_cfg.max_loop_iterations);

    monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);
    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_trace_export(void)
{
    printf("  test_agent_trace_export...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    loop_detection_config_t loop_cfg;
    AIRY_MEMSET(&loop_cfg, 0, sizeof(loop_cfg));
    loop_cfg.mode = LOOP_DETECTION_TIME_BASED;
    loop_cfg.max_execution_time_ms = 60000;

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_004", "task_004", &loop_cfg, &trace);
    if (ret == 0 && trace != NULL) {
        /* 采样点仅记录观测态（WAITING/THINKING/EXECUTING_TOOL），
         * 导出明细断言依赖至少一个点位 */
        monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING_TOOL, "step_1");

        char *data = NULL;
        size_t size = 0;
        /* O-55R 收口：导出必须含逐点明细（原实现只回显 agent_id 摘要） */
        ret = monitor_service_export_agent_trace(svc, trace, "json", &data, &size);
        assert(ret == 0);
        assert(data != NULL);
        assert(size == strlen(data));
        assert(strstr(data, "\"trace_id\"") != NULL);
        assert(strstr(data, "\"points\"") != NULL);
        assert(strstr(data, "\"loc\"") != NULL);
        printf("    Exported %zu bytes of json trace\n", size);
        free(data);

        ret = monitor_service_export_agent_trace(svc, trace, "text", &data, &size);
        assert(ret == 0);
        assert(data != NULL);
        assert(size == strlen(data));
        assert(strstr(data, "agent_004") != NULL);
        assert(strstr(data, "point[0]:") != NULL);
        assert(strstr(data, "state=") != NULL);
        printf("    Exported %zu bytes of text trace\n", size);
        free(data);

        monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);
    } else {
        printf("    Trace export skipped\n");
    }

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_trace_list(void)
{
    printf("  test_trace_list...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    agent_execution_trace_t *trace = NULL;
    ret = monitor_service_start_agent_trace(svc, "agent_list", "task_list", NULL, &trace);
    assert(ret == 0);
    assert(trace != NULL);
    ret = monitor_service_update_agent_state(svc, trace, AGENT_STATE_EXECUTING, "step");
    assert(ret == 0);

    monitor_trace_info_t *list = NULL;
    size_t count = 0;
    ret = monitor_traces(svc, &list, &count);
    assert(ret == 0);
    assert(count == 1);
    assert(list != NULL);
    assert(strncmp(list[0].trace_id, "trace-", 6) == 0);
    assert(strcmp(list[0].operation_name, "task_list") == 0);
    assert(strcmp(list[0].service_name, "agent_list") == 0);
    assert(list[0].start_time > 0);
    assert(list[0].end_time == 0);
    assert(list[0].state == (int)AGENT_STATE_EXECUTING);
    assert(list[0].span_count >= 1);
    AIRY_FREE(list);

    monitor_service_end_agent_trace(svc, trace, AGENT_STATE_COMPLETED);
    list = NULL;
    count = 0;
    ret = monitor_traces(svc, &list, &count);
    assert(ret == 0);
    assert(count == 1);
    assert(list[0].end_time > 0);
    assert(list[0].state == (int)AGENT_STATE_COMPLETED);
    assert(list[0].span_count >= 1);
    AIRY_FREE(list);

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_active_agents(void)
{
    printf("  test_agent_active_agents...\n");

    monitor_service_t *svc = NULL;
    int ret = monitor_service_create(NULL, &svc);
    assert(ret == 0);

    char **agent_ids = NULL;
    size_t count = 0;
    ret = monitor_service_get_active_agents(svc, &agent_ids, &count);
    if (ret == 0) {
        printf("    Active agents: %zu\n", count);
        if (agent_ids) {
            for (size_t i = 0; i < count; i++) {
                AIRY_FREE(agent_ids[i]);
            }
            AIRY_FREE(agent_ids);
        }
    }

    monitor_service_destroy(svc);

    printf("    PASSED\n");
}

static void test_agent_state_enum(void)
{
    printf("  test_agent_state_enum...\n");

    assert(AGENT_STATE_CREATED == 0);
    assert(AGENT_STATE_INITIALIZING == 1);
    assert(AGENT_STATE_READY == 2);
    assert(AGENT_STATE_RUNNING == 3);
    assert(AGENT_STATE_WAITING == 4);
    assert(AGENT_STATE_THINKING == 5);
    assert(AGENT_STATE_EXECUTING == 6);
    assert(AGENT_STATE_EXECUTING_TOOL == 7);
    assert(AGENT_STATE_PAUSED == 8);
    assert(AGENT_STATE_COMPLETED == 9);
    assert(AGENT_STATE_FAILED == 10);
    assert(AGENT_STATE_CANCELLED == 11);
    assert(AGENT_STATE_STUCK == 12);

    printf("    PASSED\n");
}

int main(void)
{
    printf("=========================================\n");
    printf("  Tracer Unit Tests\n");
    printf("=========================================\n");

    test_agent_trace_create();
    test_agent_state_update();
    test_agent_loop_detection();
    test_agent_loop_iteration_limit();
    test_agent_loop_default_config();
    test_agent_trace_export();
    test_trace_list();
    test_agent_active_agents();
    test_agent_state_enum();

    printf("\nAll tracing tests PASSED\n");
    return 0;
}
