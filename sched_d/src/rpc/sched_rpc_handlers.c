// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_rpc_handlers.c
 * @brief Scheduler daemon - JSON-RPC method handlers domain.
 * @details Implements the sched.* RPC method handlers (agent register/
 *          unregister, task schedule/get/cancel, DAG submit/status/list/
 *          cancel, stats/health/checkpoint). The m_* entry
 *          points translate the generated method_fn signature to the
 *          protocol-agnostic sch_* helpers; submit/query alias
 *          schedule_task/get_task. Declarations live in the generated
 *          svc_sched_d.h; the static method table in the generated main.c
 *          registers them into the method dispatcher.
 */

#include "svc_sched_d.h"

#include "airy_memory.h"
#include "cjson_helpers.h"
#include "daemon_replies.h"
#include "error.h"
#include "jsonrpc_helpers.h"
#include "param_validator.h"
#include "platform.h"
#include "sched_daemon_internal.h"
#include "svc_logger.h"

#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

static void sch_reg_agent(cJSON *params, int id, airy_sock_t client_fd);
static void sch_unreg_agent(cJSON *params, int id, airy_sock_t client_fd);
static void sch_sched_task(cJSON *params, int id, airy_sock_t client_fd);
static void sch_get_task(cJSON *params, int id, airy_sock_t client_fd);
static void sch_cancel_task(cJSON *params, int id, airy_sock_t client_fd);
static void sch_dag_submit(cJSON *params, int id, airy_sock_t client_fd);
static void sch_dag_status(cJSON *params, int id, airy_sock_t client_fd);
static void sch_dag_list(int id, airy_sock_t client_fd);
static void sch_dag_cancel(cJSON *params, int id, airy_sock_t client_fd);
static void sch_stats(int id, airy_sock_t client_fd);
static void sch_health(int id, airy_sock_t client_fd);
static void sch_ckpt_save(cJSON *params, int id, airy_sock_t client_fd);
static void sch_feedback(cJSON *params, int id, airy_sock_t client_fd);

DAEMON_RPC_SHELL(register_agent, sch_reg_agent)
DAEMON_RPC_SHELL(unregister_agent, sch_unreg_agent)
DAEMON_RPC_SHELL(schedule_task, sch_sched_task)
DAEMON_RPC_SHELL(get_task, sch_get_task)
DAEMON_RPC_SHELL(cancel, sch_cancel_task)
DAEMON_RPC_SHELL(dag_submit, sch_dag_submit)
DAEMON_RPC_SHELL(dag_status, sch_dag_status)
DAEMON_RPC_SHELL0(dag_list, sch_dag_list)
DAEMON_RPC_SHELL(dag_cancel, sch_dag_cancel)
DAEMON_RPC_SHELL0(get_stats, sch_stats)
DAEMON_RPC_SHELL0(health_check, sch_health)
DAEMON_RPC_SHELL(checkpoint_save, sch_ckpt_save)
DAEMON_RPC_SHELL(feedback, sch_feedback)

/* 短名别名：submit ≡ schedule_task，query ≡ get_task（历史契约保留） */
DAEMON_RPC_SHELL(submit, sch_sched_task)
DAEMON_RPC_SHELL(query, sch_get_task)

/* 校验并回送序列化结果：js 的所有权在本函数内终结（成功与失败两路都释放） */
static void reply_json(airy_sock_t fd, char *js, int id, const char *err)
{
    CJSON_PARSE_GUARD(obj, js, {
        AIRY_FREE(js);
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, err, id);
        return;
    });
    AIRY_FREE(js);
    JSONRPC_SEND_SUCCESS(fd, obj, id);
    obj = NULL;
}

static void sch_reg_agent(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *agent_json = jsonrpc_get_object_param(params, "agent");
    JSONRPC_REQUIRE(agent_json, client_fd, "Missing agent object", id);

    agent_info_t info = {0};
    const char *aid = get_string_field(agent_json, "agent_id", NULL);
    JSONRPC_REQUIRE(aid, client_fd, "Missing agent_id", id);
    /* agent_id/agent_name are heap-pointer fields: must be allocated with
     * AIRY_STRDUP. The original AIRY_STRNCPY_TERM(…, sizeof(char*)) wrote 7
     * bytes to a NULL pointer, inevitably SEGV (a pre-existing P0 defect,
     * fixed here). */
    info.agent_id = AIRY_STRDUP(aid);
    const char *aname = get_string_field(agent_json, "agent_name", NULL);
    info.agent_name = AIRY_STRDUP(aname ? aname : "");
    if (!info.agent_id || !info.agent_name) {
        AIRY_FREE(info.agent_id);
        AIRY_FREE(info.agent_name);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }

    info.reports_stats = cJSON_HasObjectItem(agent_json, "load_factor") ||
                         cJSON_HasObjectItem(agent_json, "success_rate") ||
                         cJSON_HasObjectItem(agent_json, "avg_response_time_ms");
    if (info.reports_stats) {
        info.load_factor = get_double_field(agent_json, "load_factor", 0.0);
        info.success_rate = get_double_field(agent_json, "success_rate", 0.0);
        info.avg_response_time_ms = get_int_field(agent_json, "avg_response_time_ms", 0);
    } else {
        /* No observed statistics reported: start from a neutral prior instead
         * of zero, so a fresh agent stays selectable and the scheduler's own
         * execution feedback becomes its evidence. */
        info.load_factor = 0.0f;
        info.success_rate = 0.5f;
        info.avg_response_time_ms = 0;
    }
    info.is_available = get_bool_field(agent_json, "is_available", false);
    info.weight = get_double_field(agent_json, "weight", 1.0);

    int ret = sched_service_register_agent(g_service, &info);

    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Register failed", id);
        SVC_LOG_ERROR("Failed to register agent: %s (error=%d)", info.agent_id, ret);
    } else {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "registered");
        cJSON_AddStringToObject(result, "agent_id", info.agent_id);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        SVC_LOG_INFO("Agent registered: %s", info.agent_id);
    }

    AIRY_FREE(info.agent_id);
    AIRY_FREE(info.agent_name);
}

static void sch_unreg_agent(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *aid_json = cJSON_GetObjectItem(params, "agent_id");
    JSONRPC_REQUIRE(cJSON_IsString(aid_json) && aid_json->valuestring && *aid_json->valuestring,
                    client_fd, "Missing agent_id", id);

    int ret = sched_service_unregister_agent(g_service, aid_json->valuestring);
    if (ret != AIRY_SUCCESS && ret != AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Unregister failed", id);
        SVC_LOG_ERROR("Failed to unregister agent: %s (error=%d)", aid_json->valuestring, ret);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "status", "unregistered");
    cJSON_AddStringToObject(result, "agent_id", aid_json->valuestring);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    SVC_LOG_INFO("Agent unregistered: %s", aid_json->valuestring);
}

static void sch_sched_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *task_json = jsonrpc_get_object_param(params, "task");
    JSONRPC_REQUIRE(task_json, client_fd, "Missing task object", id);

    sched_task_info_t task = {0};

    const char *tid = get_string_field(task_json, "task_id", NULL);
    task.task_id = tid ? AIRY_STRDUP(tid) : NULL;
    const char *desc = get_string_field(task_json, "task_description", NULL);
    task.task_description = AIRY_STRDUP(desc ? desc : "");
    if (!task.task_description) {
        AIRY_FREE(task.task_id);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    /* Empty-task guard: refuse to enqueue when both task_id and
     * task_description are missing, preventing meaningless empty tasks from
     * entering the async queue (the worker cannot select an agent/execute
     * from them) */
    if ((!tid || !*tid) && (!desc || !*desc)) {
        AIRY_FREE(task.task_id);
        AIRY_FREE(task.task_description);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS,
                           "task_id or task_description required", id);
        return;
    }

    task.priority = get_int_field(task_json, "priority", 0);
    task.timeout_ms = get_int_field(task_json, "timeout_ms", 30000);

    /* Async enqueue: return task_id + status=pending immediately; the worker
     * thread later completes select agent -> spawn -> invoke -> status
     * write-back (queried via get_task). */
    char *assigned_id = NULL;
    int ret = sched_service_submit_task(g_service, &task, &assigned_id);
    AIRY_FREE(task.task_id);
    AIRY_FREE(task.task_description);
    if (ret != AIRY_SUCCESS || !assigned_id) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Task enqueue failed", id);
        SVC_LOG_ERROR("Task enqueue failed: error=%d", ret);
        AIRY_FREE(assigned_id);
        return;
    }

    cJSON *res_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(res_obj, "task_id", assigned_id);
    cJSON_AddStringToObject(res_obj, "status", "pending");
    JSONRPC_SEND_SUCCESS(client_fd, res_obj, id);
    SVC_LOG_INFO("Task scheduled (async): %s", assigned_id);
    AIRY_FREE(assigned_id);
}

static void sch_get_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *tid = cJSON_GetObjectItem(params, "task_id");
    JSONRPC_REQUIRE(cJSON_IsString(tid) && tid->valuestring && *tid->valuestring, client_fd,
                    "Missing task_id", id);

    char *json_out = NULL;
    int ret = sched_service_get_task(g_service, tid->valuestring, &json_out);
    if (ret != AIRY_SUCCESS || !json_out) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR,
                           ret == AIRY_ERR_NOT_FOUND ? "Task not found" : "Get task failed", id);
        return;
    }

    reply_json(client_fd, json_out, id, "Invalid task data");
}

static void sch_cancel_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *tid = cJSON_GetObjectItem(params, "task_id");
    JSONRPC_REQUIRE(cJSON_IsString(tid) && tid->valuestring && *tid->valuestring, client_fd,
                    "Missing task_id", id);

    int ret = sched_service_cancel_task(g_service, tid->valuestring);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Task not found", id);
        return;
    }
    if (ret == AIRY_ERR_BUSY) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Task not cancelable", id);
        return;
    }
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Cancel failed", id);
        return;
    }

    cJSON *res_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(res_obj, "task_id", tid->valuestring);
    cJSON_AddStringToObject(res_obj, "status", "canceled");
    JSONRPC_SEND_SUCCESS(client_fd, res_obj, id);
    SVC_LOG_INFO("Task canceled via RPC: %s", tid->valuestring);
}

static void sch_dag_submit(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *dag_json = jsonrpc_get_object_param(params, "dag");
    JSONRPC_REQUIRE(dag_json, client_fd, "Missing dag object", id);
    char *dag_str = cJSON_PrintUnformatted(dag_json);
    if (!dag_str) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "JSON serialization failed", id);
        return;
    }

    char *dag_id = NULL;
    int ret = sched_service_submit_dag(g_service, dag_str, &dag_id);
    AIRY_FREE(dag_str);
    if (ret == AIRY_ERR_CYCLE_DETECTED) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "DAG cycle detected", id);
        return;
    }
    if (ret == AIRY_ERR_OVERFLOW) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "DAG exceeds capacity limits", id);
        return;
    }
    if (ret != AIRY_SUCCESS || !dag_id) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "DAG submit failed", id);
        AIRY_FREE(dag_id);
        return;
    }

    cJSON *res_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(res_obj, "dag_id", dag_id);
    cJSON_AddStringToObject(res_obj, "status", "active");
    JSONRPC_SEND_SUCCESS(client_fd, res_obj, id);
    SVC_LOG_INFO("DAG submitted via RPC: %s", dag_id);
    AIRY_FREE(dag_id);
}

static void sch_dag_status(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *did = cJSON_GetObjectItem(params, "dag_id");
    JSONRPC_REQUIRE(cJSON_IsString(did) && did->valuestring && *did->valuestring, client_fd,
                    "Missing dag_id", id);

    char *json_out = NULL;
    int ret = sched_service_get_dag(g_service, did->valuestring, &json_out);
    if (ret != AIRY_SUCCESS || !json_out) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR,
                           ret == AIRY_ERR_NOT_FOUND ? "DAG not found" : "Get DAG failed", id);
        return;
    }

    reply_json(client_fd, json_out, id, "Invalid DAG data");
}

static void sch_dag_list(int id, airy_sock_t client_fd)
{
    char *json_out = NULL;
    int ret = sched_dag_list_json(g_service, &json_out);
    if (ret != AIRY_SUCCESS || !json_out) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "List DAGs failed", id);
        return;
    }

    reply_json(client_fd, json_out, id, "Invalid DAG list data");
}

static void sch_dag_cancel(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *did = cJSON_GetObjectItem(params, "dag_id");
    JSONRPC_REQUIRE(cJSON_IsString(did) && did->valuestring && *did->valuestring, client_fd,
                    "Missing dag_id", id);

    int ret = sched_service_cancel_dag(g_service, did->valuestring);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "DAG not found", id);
        return;
    }
    if (ret == AIRY_ERR_BUSY) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "DAG not active", id);
        return;
    }
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "DAG cancel failed", id);
        return;
    }

    cJSON *res_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(res_obj, "dag_id", did->valuestring);
    cJSON_AddStringToObject(res_obj, "status", "canceled");
    JSONRPC_SEND_SUCCESS(client_fd, res_obj, id);
    SVC_LOG_INFO("DAG canceled via RPC: %s", did->valuestring);
}

static void sch_stats(int id, airy_sock_t client_fd)
{
    void *stats_data = NULL;
    int ret = sched_service_get_stats(g_service, &stats_data);

    if (ret != AIRY_SUCCESS || !stats_data) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Get stats failed", id);
        return;
    }

    reply_json(client_fd, (char *)stats_data, id, "Invalid report data");
}

static void sch_health(int id, airy_sock_t client_fd)
{
    bool healthy = false;
    (void)sched_service_health_check(g_service, &healthy);
    reply_health(client_fd, "sched_d", healthy, id);
}

static void sch_ckpt_save(cJSON *params, int id,
                                   airy_sock_t client_fd)
{
    char *json_out = NULL;
    int ret = sched_service_checkpoint_save(g_service, &json_out);
    if (ret != AIRY_SUCCESS || !json_out) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Checkpoint save failed", id);
        return;
    }

    reply_json(client_fd, json_out, id, "Invalid checkpoint data");
}

static void sch_feedback(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *aid = params ? cJSON_GetObjectItem(params, "agent_id") : NULL;
    cJSON *okj = params ? cJSON_GetObjectItem(params, "ok") : NULL;
    JSONRPC_REQUIRE(cJSON_IsString(aid) && aid->valuestring && *aid->valuestring, client_fd,
                    "Missing agent_id", id);
    JSONRPC_REQUIRE(okj && cJSON_IsBool(okj), client_fd, "Missing boolean ok", id);
    double lat = get_double_field(params, "latency_ms", 0.0);
    uint64_t latency = lat > 0.0 ? (uint64_t)lat : 0;
    int ret = sched_feedback(g_service, aid->valuestring, cJSON_IsTrue(okj), latency);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd,
                           ret == AIRY_ERR_NOT_FOUND ? JSONRPC_INVALID_PARAMS :
                                                       JSONRPC_INTERNAL_ERROR,
                           ret == AIRY_ERR_NOT_FOUND ? "Agent not found" : "Feedback failed", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "agent_id", aid->valuestring);
    cJSON_AddBoolToObject(result, "ok", cJSON_IsTrue(okj));
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}
