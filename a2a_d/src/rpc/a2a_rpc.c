// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file a2a_rpc.c
 * @brief a2a.* RPC 方法域：Agent Card 注册 / 发现、任务生命周期、
 *        消息投递、计数与健康面。
 *
 * 由 main.c 按单一职责拆分（0.1.19 gen5 装配）：method_fn 薄壳 m_* 把
 * 机制层注入的 &client_fd 翻译为协议无关的 handler（cJSON*, int,
 * airy_sock_t）。L2 协议别名 send → send_message、receive → get_task
 * （02-l2-service-protocol.md）。
 *
 * 结果成型下沉到适配器（route 层）后，业务 handler 只做薄透传：成功即把
 * 适配器结果 JSON 直接回给客户端，失败按既有错误码/文案回错，本层不再
 * 重建结果对象，避免双重成型。
 */

#include "airy_memory.h"
#include "error.h"
#include "a2a_d_internal.h"
#include "svc_a2a_d.h"

#include "jsonrpc_helpers.h"
#include "param_validator.h"
#include "svc_logger.h"

#include <time.h>

static void a2a_reg_agent(cJSON *params, int id, airy_sock_t fd);
static void a2a_unreg_agent(cJSON *params, int id, airy_sock_t fd);
static void a2a_discover(cJSON *params, int id, airy_sock_t fd);
static void a2a_new_task(cJSON *params, int id, airy_sock_t fd);
static void a2a_upd_task(cJSON *params, int id, airy_sock_t fd);
static void a2a_cancel_task(cJSON *params, int id, airy_sock_t fd);
static void a2a_get_task(cJSON *params, int id, airy_sock_t fd);
static void a2a_send_msg(cJSON *params, int id, airy_sock_t fd);
static void a2a_count(int id, airy_sock_t fd);
static void a2a_health(int id, airy_sock_t fd);
static void a2a_stats(int id, airy_sock_t fd);

DAEMON_RPC_SHELL(register_agent, a2a_reg_agent)
DAEMON_RPC_SHELL(unregister_agent, a2a_unreg_agent)
DAEMON_RPC_SHELL(discover_agents, a2a_discover)
DAEMON_RPC_SHELL(create_task, a2a_new_task)
DAEMON_RPC_SHELL(update_task, a2a_upd_task)
DAEMON_RPC_SHELL(cancel_task, a2a_cancel_task)
DAEMON_RPC_SHELL(get_task, a2a_get_task)
DAEMON_RPC_SHELL(send_message, a2a_send_msg)

/* L2 协议别名：a2a.send == send_message；a2a.receive == get_task。 */
DAEMON_RPC_SHELL(send, a2a_send_msg)
DAEMON_RPC_SHELL(receive, a2a_get_task)

DAEMON_RPC_SHELL0(count, a2a_count)
DAEMON_RPC_SHELL0(health_check, a2a_health)
DAEMON_RPC_SHELL0(get_stats, a2a_stats)

static char *a2a_to_str(cJSON *obj)
{
    if (!obj)
        return NULL;
    return cJSON_PrintUnformatted(obj);
}

static void send_result(airy_sock_t fd, int id, char *result_json)
{
    cJSON *result = result_json ? cJSON_Parse(result_json) : NULL;
    if (!result) {
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "Result serialize failed", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(fd, result, id);
}

/* 单 SSoT 结果回执机制件：服务调用返回后，成功即回送适配器结果，
 * 失败按 err_code/err_msg 回错（op 非空时追加诊断日志），并统一释放
 * result_json。各 handler 借此把「判错—回错—释放—回送—释放」尾折叠为
 * 一次调用，避免八份同构尾散落。 */
static void reply_result(airy_sock_t fd, int id, int ret, char *result_json,
                         int err_code, const char *err_msg, const char *op)
{
    if (ret == AIRY_SUCCESS) {
        send_result(fd, id, result_json);
        a2a_result_free(result_json);
        return;
    }

    JSONRPC_SEND_ERROR(fd, err_code, err_msg, id);
    if (op)
        SVC_LOG_ERROR("a2a.%s failed: error=%d", op, ret);
    a2a_result_free(result_json);
}

static void a2a_reg_agent(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *agent_id = cJSON_GetObjectItem(params, "id");
    cJSON *name = cJSON_GetObjectItem(params, "name");

    JSONRPC_REQUIRE(agent_id && cJSON_IsString(agent_id), client_fd, "Missing id string", id);
    JSONRPC_REQUIRE(name && cJSON_IsString(name), client_fd, "Missing name string", id);

    char *card_json = a2a_to_str(params);
    if (!card_json) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Card serialize failed", id);
        return;
    }

    char *result_json = NULL;
    int ret = a2a_service_register_agent(g_service, card_json, &result_json);
    AIRY_FREE(card_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_INTERNAL_ERROR,
                 "Agent register failed", "register_agent");
}

static void a2a_unreg_agent(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *agent_id = cJSON_GetObjectItem(params, "agent_id");
    JSONRPC_REQUIRE(agent_id && cJSON_IsString(agent_id), client_fd, "Missing agent_id", id);

    char *result_json = NULL;
    int ret = a2a_service_unregister_agent(g_service, agent_id->valuestring, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_NOT_FOUND,
                 "Agent not found", NULL);
}

static void a2a_discover(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *capability = cJSON_GetObjectItem(params, "capability");
    cJSON *skill = cJSON_GetObjectItem(params, "skill");

    const char *cap_str =
        (capability && cJSON_IsString(capability)) ? capability->valuestring : NULL;
    const char *skill_str = (skill && cJSON_IsString(skill)) ? skill->valuestring : NULL;

    char *result_json = NULL;
    int ret = a2a_service_discover_agents(g_service, cap_str, skill_str, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_INTERNAL_ERROR,
                 "Discover failed", NULL);
}

static void a2a_new_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *agent_id = cJSON_GetObjectItem(params, "agent_id");
    cJSON *description = cJSON_GetObjectItem(params, "description");
    cJSON *input = cJSON_GetObjectItem(params, "input");

    JSONRPC_REQUIRE(agent_id && cJSON_IsString(agent_id), client_fd, "Missing agent_id", id);
    JSONRPC_REQUIRE(description && cJSON_IsString(description), client_fd,
                    "Missing description", id);

    const char *input_str = (input && cJSON_IsString(input)) ? input->valuestring : NULL;

    char *result_json = NULL;
    int ret = a2a_service_create_task(g_service, agent_id->valuestring, description->valuestring,
                                      input_str, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_INTERNAL_ERROR,
                 "Task create failed", "create_task");
}

static void a2a_upd_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *task_id = cJSON_GetObjectItem(params, "task_id");
    cJSON *state = cJSON_GetObjectItem(params, "state");
    cJSON *output = cJSON_GetObjectItem(params, "output");
    cJSON *progress = cJSON_GetObjectItem(params, "progress");

    JSONRPC_REQUIRE(task_id && cJSON_IsString(task_id), client_fd, "Missing task_id", id);
    JSONRPC_REQUIRE(state && cJSON_IsNumber(state), client_fd, "Missing state", id);

    const char *output_str = (output && cJSON_IsString(output)) ? output->valuestring : NULL;
    double prog = (progress && cJSON_IsNumber(progress)) ? progress->valuedouble : 0.0;

    char *result_json = NULL;
    int ret = a2a_service_update_task(g_service, task_id->valuestring, state->valueint, output_str,
                                      prog, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_NOT_FOUND,
                 "Task not found", NULL);
}

static void a2a_cancel_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *task_id = cJSON_GetObjectItem(params, "task_id");
    cJSON *reason = cJSON_GetObjectItem(params, "reason");

    JSONRPC_REQUIRE(task_id && cJSON_IsString(task_id), client_fd, "Missing task_id", id);

    const char *reason_str = (reason && cJSON_IsString(reason)) ? reason->valuestring : NULL;

    char *result_json = NULL;
    int ret = a2a_service_cancel_task(g_service, task_id->valuestring, reason_str, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_NOT_FOUND,
                 "Task not found", NULL);
}

static void a2a_get_task(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *task_id = cJSON_GetObjectItem(params, "task_id");
    JSONRPC_REQUIRE(task_id && cJSON_IsString(task_id), client_fd, "Missing task_id", id);

    char *result_json = NULL;
    int ret = a2a_service_get_task(g_service, task_id->valuestring, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_NOT_FOUND,
                 "Task not found", NULL);
}

static void a2a_send_msg(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *target = cJSON_GetObjectItem(params, "target_agent_id");
    cJSON *role = cJSON_GetObjectItem(params, "role");
    cJSON *content = cJSON_GetObjectItem(params, "content");

    JSONRPC_REQUIRE(target && cJSON_IsString(target), client_fd, "Missing target_agent_id", id);
    JSONRPC_REQUIRE(role && cJSON_IsString(role), client_fd, "Missing role", id);
    JSONRPC_REQUIRE(content && cJSON_IsString(content), client_fd, "Missing content", id);

    char *result_json = NULL;
    int ret = a2a_service_send_message(g_service, target->valuestring, role->valuestring,
                                       content->valuestring, &result_json);
    reply_result(client_fd, id, ret, result_json, JSONRPC_INTERNAL_ERROR,
                 "Send message failed", "send_message");
}

static void a2a_count(int id, airy_sock_t client_fd)
{
    size_t agent_count = 0;
    size_t task_count = 0;
    if (g_service)
        (void)a2a_service_stats(g_service, &agent_count, &task_count);

    cJSON *result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "agent_count", (double)agent_count);
    cJSON_AddNumberToObject(result, "task_count", (double)task_count);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void a2a_health(int id, airy_sock_t client_fd)
{
    bool healthy = g_service != NULL;
    size_t agent_count = 0;
    size_t task_count = 0;
    if (healthy)
        healthy = a2a_service_stats(g_service, &agent_count, &task_count) == AIRY_SUCCESS;

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "service", "a2a_d");
    cJSON_AddBoolToObject(result, "healthy", healthy);
    cJSON_AddNumberToObject(result, "agent_count", (double)agent_count);
    cJSON_AddNumberToObject(result, "task_count", (double)task_count);
    cJSON_AddNumberToObject(result, "timestamp", (double)(uint64_t)time(NULL) * 1000);

    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void a2a_stats(int id, airy_sock_t client_fd)
{
    a2a_svc_metrics_t m = {0};
    if (g_service)
        (void)a2a_metrics_get(g_service, &m);

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "daemon", "a2a_d");
    cJSON_AddNumberToObject(result, "agents", (double)m.agents);
    cJSON_AddNumberToObject(result, "tasks", (double)m.tasks);
    cJSON_AddNumberToObject(result, "active", (double)m.active);
    cJSON_AddNumberToObject(result, "completed", (double)m.completed);
    cJSON_AddNumberToObject(result, "failed", (double)m.failed);
    cJSON_AddNumberToObject(result, "avg_delegation_ms", m.avg_delegation_ms);
    cJSON_AddNumberToObject(result, "avg_consensus_ms", m.avg_consensus_ms);
    cJSON_AddNumberToObject(result, "capabilities", (double)m.capabilities);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}
