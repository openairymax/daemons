// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file monit_rpc.c
 * @brief monit.* RPC 方法域：指标记录 / 查询 / 告警触发与解除 /
 *        健康检查 / 报表导出 / 心跳 / 服务统计。
 *
 * 由 main.c 按单一职责拆分（0.1.19 gen5 装配）：method_fn 薄壳 m_*
 * 把机制层注入的 &client_fd 翻译为协议无关的 handler（cJSON*, int,
 * airy_sock_t）。L2 协议别名 metrics->get_metrics、alert_raise->
 * trigger_alert（02-l2-service-protocol.md）。
 */

#include "airy_memory.h"
#include "error.h"
#include "monit_d_internal.h"
#include "svc_monit_d.h"

#include "jsonrpc_helpers.h"
#include "param_validator.h"
#include "svc_logger.h"

#include <string.h>
#include <time.h>

static void handle_record_metric(cJSON *params, int id, airy_sock_t client_fd);
static void handle_record_log(cJSON *params, int id, airy_sock_t client_fd);
static void handle_get_metrics(cJSON *params, int id, airy_sock_t client_fd);
static void handle_get_stats(int id, airy_sock_t client_fd);
static void free_alert_info_list(alert_info_t **alerts, size_t count);
static void handle_trigger_alert(cJSON *params, int id, airy_sock_t client_fd);
static void handle_get_alerts(int id, airy_sock_t client_fd);
static void handle_health_check(cJSON *params, int id, airy_sock_t client_fd);
static void handle_generate_report(int id, airy_sock_t client_fd);
static void handle_heartbeat(cJSON *params, int id, airy_sock_t client_fd);
static void handle_alert_resolve(cJSON *params, int id, airy_sock_t client_fd);
static void handle_trace_start(cJSON *params, int id, airy_sock_t client_fd);
static void handle_trace_update(cJSON *params, int id, airy_sock_t client_fd);
static void handle_trace_end(cJSON *params, int id, airy_sock_t client_fd);
static void handle_trace_export(cJSON *params, int id, airy_sock_t client_fd);
static void handle_trace_list(cJSON *params, int id, airy_sock_t client_fd);

DAEMON_RPC_SHELL(record_metric, handle_record_metric)
DAEMON_RPC_SHELL(record_log, handle_record_log)
DAEMON_RPC_SHELL(get_metrics, handle_get_metrics)
DAEMON_RPC_SHELL(trigger_alert, handle_trigger_alert)
DAEMON_RPC_SHELL0(get_alerts, handle_get_alerts)
DAEMON_RPC_SHELL(health_check, handle_health_check)
DAEMON_RPC_SHELL0(generate_report, handle_generate_report)
DAEMON_RPC_SHELL(heartbeat, handle_heartbeat)

/* L2 协议别名：monit.metrics == get_metrics；monit.alert_raise ==
 * trigger_alert（02-l2-service-protocol.md）。 */
DAEMON_RPC_SHELL(metrics, handle_get_metrics)
DAEMON_RPC_SHELL(alert_raise, handle_trigger_alert)
DAEMON_RPC_SHELL(alert_resolve, handle_alert_resolve)
DAEMON_RPC_SHELL0(get_stats, handle_get_stats)

/* Agent 执行轨迹四方法（O-51）：start/update/end/export 走活跃表按
 * trace_id 索引句柄。 */
DAEMON_RPC_SHELL(trace_start, handle_trace_start)
DAEMON_RPC_SHELL(trace_update, handle_trace_update)
DAEMON_RPC_SHELL(trace_end, handle_trace_end)
DAEMON_RPC_SHELL(trace_export, handle_trace_export)
DAEMON_RPC_SHELL(trace_list, handle_trace_list)

static void handle_record_metric(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *metric_json = jsonrpc_get_object_param(params, "metric");
    JSONRPC_REQUIRE(metric_json, client_fd, "Missing metric object", id);

    metric_info_t metric = {0};
    const char *mname = get_string_field(metric_json, "name", NULL);
    JSONRPC_REQUIRE(mname, client_fd, "Missing metric name", id);

    metric.name = AIRY_STRDUP(mname);
    metric.description = (char *)get_string_field(metric_json, "description", NULL);
    metric.type = (metric_type_t)get_int_field(metric_json, "type", 0);
    metric.value = get_double_field(metric_json, "value", 0.0);

    metric.timestamp = (uint64_t)time(NULL) * 1000;

    int ret = monitor_service_record_metric(g_service, &metric);

    AIRY_FREE((void *)metric.name);

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Record metric failed", id);
        SVC_LOG_ERROR("Failed to record metric: %s (error=%d)", mname, ret);
    } else {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "recorded");
        cJSON_AddStringToObject(result, "metric_name", mname);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        SVC_LOG_DEBUG("Metric recorded: %s", mname);
    }
}

static void handle_record_log(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *log_json = jsonrpc_get_object_param(params, "log");
    JSONRPC_REQUIRE(log_json, client_fd, "Missing log object", id);

    const char *message = get_string_field(log_json, "message", NULL);
    JSONRPC_REQUIRE(message, client_fd, "Missing log message", id);

    log_info_t log = {0};
    log.level = (log_level_t)get_int_field(log_json, "level", LOG_LEVEL_INFO);
    log.message = (char *)message;
    log.service_name = (char *)get_string_field(log_json, "service_name", NULL);
    log.file = (char *)get_string_field(log_json, "file", NULL);
    log.line = get_int_field(log_json, "line", 0);
    log.function = (char *)get_string_field(log_json, "function", NULL);
    log.timestamp = (uint64_t)time(NULL) * 1000;

    int ret = monit_svc_record_log(g_service, &log);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Record log failed", id);
        SVC_LOG_ERROR("Failed to record log (error=%d)", ret);
    } else {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "recorded");
        cJSON_AddStringToObject(result, "service_name",
                                log.service_name ? log.service_name : "unknown");
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        SVC_LOG_DEBUG("Log recorded: %s", message);
    }
}

static void handle_get_metrics(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *filter = get_string_field(params, "metric_name", NULL);

    metric_info_t **metrics = NULL;
    size_t count = 0;
    int ret = monitor_service_get_metrics(g_service, filter, &metrics, &count);

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Get metrics failed", id);
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < count && metrics && metrics[i]; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "name", metrics[i]->name);
        if (metrics[i]->description)
            cJSON_AddStringToObject(m, "description", metrics[i]->description);
        cJSON_AddNumberToObject(m, "type", metrics[i]->type);
        cJSON_AddNumberToObject(m, "value", metrics[i]->value);
        cJSON_AddNumberToObject(m, "timestamp", (double)metrics[i]->timestamp);
        cJSON_AddItemToArray(arr, m);
    }

    AIRY_FREE(metrics);

    JSONRPC_SEND_SUCCESS(client_fd, arr, id);
}

static void handle_get_stats(int id, airy_sock_t client_fd)
{
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "daemon", "monit_d");
    cJSON_AddNumberToObject(result, "uptime_s",
                            (double)((uint64_t)time(NULL) - (uint64_t)g_service_start_time));
    if (g_service) {
        metric_info_t **metrics = NULL;
        size_t mcount = 0;
        if (monitor_service_get_metrics(g_service, NULL, &metrics, &mcount) == AIRY_SUCCESS) {
            cJSON_AddNumberToObject(result, "metrics", (double)mcount);
            AIRY_FREE(metrics);
        } else {
            cJSON_AddNumberToObject(result, "metrics", 0);
        }
        alert_info_t **alerts = NULL;
        size_t acount = 0;
        if (monitor_service_get_alerts(g_service, &alerts, &acount) == AIRY_SUCCESS) {
            int resolved = 0;
            for (size_t i = 0; i < acount && alerts && alerts[i]; i++) {
                if (alerts[i]->is_resolved)
                    resolved++;
            }
            cJSON_AddNumberToObject(result, "alerts", (double)acount);
            cJSON_AddNumberToObject(result, "alerts_resolved", (double)resolved);
            free_alert_info_list(alerts, acount);
        } else {
            cJSON_AddNumberToObject(result, "alerts", 0);
            cJSON_AddNumberToObject(result, "alerts_resolved", 0);
        }
    }
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_trigger_alert(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *alert_json = jsonrpc_get_object_param(params, "alert");
    JSONRPC_REQUIRE(alert_json, client_fd, "Missing alert object", id);

    alert_info_t alert = {0};
    alert.alert_id = (char *)get_string_field(alert_json, "alert_id", NULL);
    alert.message = (char *)get_string_field(alert_json, "message", NULL);
    alert.level = (alert_level_t)get_int_field(alert_json, "level", 0);
    alert.service_name = (char *)get_string_field(alert_json, "service_name", NULL);
    alert.resource_id = (char *)get_string_field(alert_json, "resource_id", NULL);

    alert.timestamp = (uint64_t)time(NULL) * 1000;
    alert.is_resolved = false;

    int ret = monitor_service_trigger_alert(g_service, &alert);
    const char *alert_id = alert.alert_id ? alert.alert_id : "unknown";

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Trigger alert failed", id);
        SVC_LOG_ERROR("Failed to trigger alert: %s (error=%d)", alert_id, ret);
    } else {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "triggered");
        if (alert.alert_id)
            cJSON_AddStringToObject(result, "alert_id", alert.alert_id);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        SVC_LOG_INFO("Alert triggered: %s", alert_id);
    }
}

static void free_alert_info_list(alert_info_t **alerts, size_t count)
{
    if (!alerts)
        return;
    for (size_t i = 0; i < count && alerts[i]; i++) {
        AIRY_FREE(alerts[i]->alert_id);
        AIRY_FREE(alerts[i]->message);
        AIRY_FREE(alerts[i]->service_name);
        AIRY_FREE(alerts[i]->resource_id);
        AIRY_FREE(alerts[i]);
    }
    AIRY_FREE(alerts);
}

static void handle_get_alerts(int id, airy_sock_t client_fd)
{
    alert_info_t **alerts = NULL;
    size_t count = 0;
    int ret = monitor_service_get_alerts(g_service, &alerts, &count);

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Get alerts failed", id);
        return;
    }

    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < count && alerts && alerts[i]; i++) {
        cJSON *a = cJSON_CreateObject();
        if (alerts[i]->alert_id)
            cJSON_AddStringToObject(a, "alert_id", alerts[i]->alert_id);
        if (alerts[i]->message)
            cJSON_AddStringToObject(a, "message", alerts[i]->message);
        cJSON_AddNumberToObject(a, "level", alerts[i]->level);
        if (alerts[i]->service_name)
            cJSON_AddStringToObject(a, "service_name", alerts[i]->service_name);
        cJSON_AddBoolToObject(a, "is_resolved", alerts[i]->is_resolved);
        cJSON_AddNumberToObject(a, "timestamp", (double)alerts[i]->timestamp);
        cJSON_AddItemToArray(arr, a);
    }

    free_alert_info_list(alerts, count);

    JSONRPC_SEND_SUCCESS(client_fd, arr, id);
}

static void handle_health_check(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *service_name = get_string_field(params, "service_name", "unknown");

    health_check_result_t *result = NULL;
    int ret = monitor_service_health_check(g_service, service_name, &result);

    if (ret != AIRY_SUCCESS || !result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Health check failed", id);
        return;
    }

    cJSON *res_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(res_obj, "service_name", result->service_name);
    cJSON_AddBoolToObject(res_obj, "healthy", result->is_healthy);
    if (result->status_message)
        cJSON_AddStringToObject(res_obj, "status_message", result->status_message);
    cJSON_AddNumberToObject(res_obj, "timestamp", (double)result->timestamp);

    JSONRPC_SEND_SUCCESS(client_fd, res_obj, id);

    AIRY_FREE(result->service_name);
    AIRY_FREE(result->status_message);
    AIRY_FREE(result);
}

static void handle_generate_report(int id, airy_sock_t client_fd)
{
    char *report = NULL;
    int ret = monitor_service_generate_report(g_service, &report);

    if (ret != AIRY_SUCCESS || !report) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Generate report failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "report", report);
    cJSON_AddNumberToObject(result, "generated_at", (double)(uint64_t)time(NULL) * 1000);
    AIRY_FREE(report);

    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_heartbeat(cJSON *params, int id, airy_sock_t client_fd)
{
    metric_info_t metric = {0};
    metric.name = AIRY_STRDUP("heartbeat");
    metric.description = (char *)get_string_field(params, "description", NULL);
    metric.type = METRIC_TYPE_COUNTER;
    metric.value = get_double_field(params, "value", 1.0);
    metric.timestamp = (uint64_t)time(NULL) * 1000;

    int ret = monitor_service_record_metric(g_service, &metric);
    AIRY_FREE((void *)metric.name);

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Heartbeat record failed", id);
        SVC_LOG_ERROR("monit.heartbeat record failed: error=%d", ret);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "received", true);
    cJSON_AddStringToObject(result, "service", "monit_d");
    cJSON_AddNumberToObject(result, "timestamp", (double)metric.timestamp);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_DEBUG("Heartbeat recorded: timestamp=%llu", (unsigned long long)metric.timestamp);
}

static void handle_alert_resolve(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *alert_id = get_string_field(params, "alert_id", NULL);
    JSONRPC_REQUIRE(alert_id, client_fd, "Missing alert_id", id);

    int ret = monitor_service_resolve_alert(g_service, alert_id);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND, "Alert not found", id);
        return;
    }
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Alert resolve failed", id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "resolved", true);
    cJSON_AddStringToObject(result, "alert_id", alert_id);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_INFO("Alert resolved via RPC: %s", alert_id);
}

static void handle_trace_start(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *agent_id = get_string_field(params, "agent_id", NULL);
    JSONRPC_REQUIRE(agent_id, client_fd, "Missing agent_id", id);
    const char *task_id = get_string_field(params, "task_id", NULL);

    agent_execution_trace_t *trace = NULL;
    int ret = monitor_service_start_agent_trace(g_service, agent_id, task_id, NULL, &trace);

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

static void handle_trace_update(cJSON *params, int id, airy_sock_t client_fd)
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

static void handle_trace_end(cJSON *params, int id, airy_sock_t client_fd)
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

static void handle_trace_export(cJSON *params, int id, airy_sock_t client_fd)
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
static void handle_trace_list(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *filter = get_string_field(params, "trace_id", NULL);

    monitor_trace_info_t *list = NULL;
    size_t count = 0;
    int ret = monitor_service_list_traces(g_service, &list, &count);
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
        cJSON_AddStringToObject(item, "trace_id", list[i].trace_id);
        cJSON_AddStringToObject(item, "operation_name", list[i].operation_name);
        cJSON_AddStringToObject(item, "service_name", list[i].service_name);
        cJSON_AddNumberToObject(item, "start_time", (double)list[i].start_time);
        cJSON_AddNumberToObject(item, "end_time", (double)list[i].end_time);
        cJSON_AddNumberToObject(item, "status", (double)list[i].status);
        cJSON_AddNumberToObject(item, "span_count", (double)list[i].span_count);
        cJSON_AddBoolToObject(item, "active", list[i].end_time == 0);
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
