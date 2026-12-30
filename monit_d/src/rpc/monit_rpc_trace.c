// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file monit_rpc_trace.c
 * @brief monit.* 轨迹方法域：start / update / end / export / list。
 * @details 自 monit_rpc.c 拆出（单一职责 + 单文件规模控制）；全局服务
 *          句柄与协议宏来自 monit_d_internal.h / jsonrpc_helpers.h。
 */

#include "monit_rpc_trace.h"
#include "monit_d_internal.h"

#include "airy_memory.h"
#include "error.h"
#include "param_validator.h"
#include "svc_logger.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static void trace_fill(cJSON *item, const monitor_trace_info_t *t)
{
    cJSON_AddStringToObject(item, "trace_id", t->trace_id);
    cJSON_AddStringToObject(item, "operation_name", t->operation_name);
    cJSON_AddStringToObject(item, "service_name", t->service_name);
    cJSON_AddNumberToObject(item, "start_time", (double)t->start_time);
    cJSON_AddNumberToObject(item, "end_time", (double)t->end_time);
    cJSON_AddNumberToObject(item, "status", (double)t->status);
    cJSON_AddNumberToObject(item, "state", (double)t->state);
    cJSON_AddNumberToObject(item, "span_count", (double)t->span_count);
    cJSON_AddBoolToObject(item, "active", t->end_time == 0);
}

static int trace_cfg_mode(const cJSON *mode, loop_detection_mode_t *out)
{
    static const struct {
        const char *name;
        loop_detection_mode_t mode;
    } k_map[] = {
        {"time", LOOP_DETECTION_TIME_BASED},
        {"pattern", LOOP_DETECTION_PATTERN_BASED},
        {"resource", LOOP_DETECTION_RESOURCE_BASED},
        {"hybrid", LOOP_DETECTION_HYBRID},
    };
    if (!cJSON_IsString(mode))
        return 0;
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (strcmp(mode->valuestring, k_map[i].name) == 0) {
            *out = k_map[i].mode;
            return 1;
        }
    }
    return 0;
}

static int trace_loop_cfg(const cJSON *params, loop_detection_config_t *cfg)
{
    if (!cJSON_IsObject(params) || !cfg)
        return 0;
    int custom = trace_cfg_mode(cJSON_GetObjectItem(params, "mode"), &cfg->mode);
    cJSON *max_ms = cJSON_GetObjectItem(params, "max_execution_time_ms");
    if (cJSON_IsNumber(max_ms) && max_ms->valuedouble >= 0) {
        cfg->max_execution_time_ms = (uint64_t)max_ms->valuedouble;
        custom = 1;
    }
    cJSON *max_iter = cJSON_GetObjectItem(params, "max_loop_iterations");
    if (cJSON_IsNumber(max_iter) && max_iter->valuedouble >= 0) {
        cfg->max_loop_iterations = (size_t)max_iter->valuedouble;
        custom = 1;
    }
    cJSON *win = cJSON_GetObjectItem(params, "pattern_window_size");
    if (cJSON_IsNumber(win) && win->valuedouble >= 0) {
        cfg->pattern_window_size = (size_t)win->valuedouble;
        custom = 1;
    }
    cJSON *alert = cJSON_GetObjectItem(params, "enable_alerting");
    if (cJSON_IsBool(alert)) {
        cfg->enable_alerting = cJSON_IsTrue(alert) ? true : false;
        custom = 1;
    }
    return custom;
}

void trace_start_rpc(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *agent_id = get_string_field(params, "agent_id", NULL);
    JSONRPC_REQUIRE(agent_id, client_fd, "Missing agent_id", id);
    const char *task_id = get_string_field(params, "task_id", NULL);

    loop_detection_config_t lcfg = LOOP_DETECTION_CONFIG_DEFAULT;
    int custom = trace_loop_cfg(params, &lcfg);

    agent_execution_trace_t *trace = NULL;
    int ret = monitor_service_start_agent_trace(g_service, agent_id, task_id,
                                                custom ? &lcfg : NULL, &trace);

    if (ret == AIRY_SUCCESS) {
        ret = monit_trace_add(g_service, trace);
        if (ret != AIRY_SUCCESS) {
            (void)monitor_service_end_agent_trace(g_service, trace, AGENT_STATE_CANCELLED);
            trace = NULL;
        }
    }

    if (ret != AIRY_SUCCESS || !trace) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Start agent trace failed", id);
        SVC_LOG_ERROR("trace_start failed: agent=%s error=%d", agent_id, ret);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "trace_id", trace->trace_id);
    cJSON_AddStringToObject(result, "agent_id", agent_id);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_DEBUG("Trace started: trace_id=%s agent_id=%s", trace->trace_id, agent_id);
}

void trace_upd_rpc(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *trace_id = get_string_field(params, "trace_id", NULL);
    JSONRPC_REQUIRE(trace_id, client_fd, "Missing trace_id", id);

    cJSON *state_json = cJSON_GetObjectItem(params, "state");
    JSONRPC_REQUIRE(cJSON_IsNumber(state_json), client_fd, "Missing state", id);
    int state = state_json->valueint;
    JSONRPC_REQUIRE(state >= 0 && state < AGENT_STATE_COUNT, client_fd, "Invalid state", id);

    const char *location = get_string_field(params, "location", NULL);

    int ret = monit_trace_apply(g_service, trace_id, MONIT_TRACE_OP_UPDATE, state, location,
                                NULL, NULL);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Trace not found", id);
        return;
    }
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Update agent state failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "trace_id", trace_id);
    cJSON_AddNumberToObject(result, "state", state);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

void trace_end_rpc(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *trace_id = get_string_field(params, "trace_id", NULL);
    JSONRPC_REQUIRE(trace_id, client_fd, "Missing trace_id", id);

    int state = get_int_field(params, "state", (int)AGENT_STATE_COMPLETED);
    JSONRPC_REQUIRE(state >= 0 && state < AGENT_STATE_COUNT, client_fd, "Invalid state", id);

    int ret = monit_trace_apply(g_service, trace_id, MONIT_TRACE_OP_END, state, NULL, NULL, NULL);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Trace not found", id);
        return;
    }
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "End agent trace failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ended", true);
    cJSON_AddStringToObject(result, "trace_id", trace_id);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_DEBUG("Trace ended: trace_id=%s state=%d", trace_id, state);
}

void trace_exp_rpc(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *trace_id = get_string_field(params, "trace_id", NULL);
    JSONRPC_REQUIRE(trace_id, client_fd, "Missing trace_id", id);
    const char *format = get_string_field(params, "format", "json");

    char *data = NULL;
    size_t size = 0;
    int ret = monit_trace_apply(g_service, trace_id, MONIT_TRACE_OP_EXPORT, 0, format, &data,
                                &size);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Trace not found", id);
        return;
    }
    if (ret != AIRY_SUCCESS || !data) {
        AIRY_FREE(data);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Export agent trace failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "trace_id", trace_id);
    cJSON_AddStringToObject(result, "format", format);
    cJSON_AddStringToObject(result, "data", data);
    cJSON_AddNumberToObject(result, "size", (double)size);
    AIRY_FREE(data);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* 列出轨迹摘要；trace_id 可选，作为精确过滤条件。 */
void trace_list_rpc(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *filter = get_string_field(params, "trace_id", NULL);

    monitor_trace_info_t *list = NULL;
    size_t count = 0;
    int ret = monitor_traces(g_service, &list, &count);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "List traces failed", id);
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        AIRY_FREE(list);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    size_t emitted = 0;
    for (size_t i = 0; i < count; i++) {
        if (filter && strcmp(list[i].trace_id, filter) != 0)
            continue;
        cJSON *item = cJSON_CreateObject();
        if (!item)
            break;
        trace_fill(item, &list[i]);
        cJSON_AddItemToArray(arr, item);
        emitted++;
    }
    AIRY_FREE(list);

    cJSON *result = cJSON_CreateObject();
    if (!result) {
        cJSON_Delete(arr);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddNumberToObject(result, "count", (double)emitted);
    cJSON_AddItemToObject(result, "traces", arr);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

int mon_trace_fmt(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 32 || !g_service)
        return -1;
    monitor_trace_info_t *list = NULL;
    size_t count = 0;
    if (monitor_traces(g_service, &list, &count) != AIRY_SUCCESS) {
        AIRY_FREE(list);
        return -1;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = root ? cJSON_CreateArray() : NULL;
    if (!root || !arr) {
        cJSON_Delete(root);
        AIRY_FREE(list);
        return -1;
    }
    size_t emitted = 0;
    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        if (!item)
            break;
        trace_fill(item, &list[i]);
        cJSON_AddItemToArray(arr, item);
        emitted++;
    }
    AIRY_FREE(list);
    cJSON_AddNumberToObject(root, "count", (double)emitted);
    cJSON_AddItemToObject(root, "traces", arr);
    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed)
        return -1;
    int n = snprintf(buffer, buffer_size, "%s", printed);
    cJSON_free(printed);
    return (n > 0 && (size_t)n < buffer_size) ? n : -1;
}
