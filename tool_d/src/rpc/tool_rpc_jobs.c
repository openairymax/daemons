/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_rpc_jobs.c
 * @brief tool.* 作业与审批 RPC 方法域：健康检查 / 统计 / 待审批 /
 *        审批裁决 / 审批干跑 / 异步提交 / 轮询 / 取消 / 作业历史 /
 *        完成判据复核。
 *
 * 与 tool_rpc.c 按单一职责拆分：tool_rpc.c 承载工具目录注册与
 * 同步执行域，本文件承载作业生命周期与审批交互域。method_fn 薄壳
 * m_* 把机制层注入的 &client_fd 翻译为协议无关的 handler。
 */

#include "airy_memory.h"
#include "airy_verify.h"
#include "error.h"
#include "svc_tool_d.h"
#include "tool_d_internal.h"

#include "daemon_replies.h"
#include "jsonrpc_helpers.h"
#include "param_validator.h"
#include "svc_logger.h"

#include "job/tool_job.h"
#include "rpc/tool_probe.h"
#include "verify/tool_verify.h"

static void handle_health_check(int id, airy_sock_t fd);
static void handle_stats(int id, airy_sock_t fd);
static void handle_pending(cJSON *params, int id, airy_sock_t fd);
static void handle_approve(cJSON *params, int id, airy_sock_t fd);
static void rpc_appr_probe(cJSON *params, int id, airy_sock_t fd);
static void handle_submit(cJSON *params, int id, airy_sock_t fd);
static void handle_poll(cJSON *params, int id, airy_sock_t fd);
static void handle_cancel(cJSON *params, int id, airy_sock_t fd);
static void handle_jobs(cJSON *params, int id, airy_sock_t fd);
static void handle_verify(cJSON *params, int id, airy_sock_t fd);

DAEMON_RPC_SHELL0(health_check, handle_health_check)
DAEMON_RPC_SHELL0(get_stats, handle_stats)
DAEMON_RPC_SHELL(pending, handle_pending)
DAEMON_RPC_SHELL(approve, handle_approve)
/* N-9：审批干跑——只判会不会走到交互等待，agent 循环据此先亮凭据。 */
DAEMON_RPC_SHELL(approval_probe, rpc_appr_probe)
DAEMON_RPC_SHELL(submit, handle_submit)
DAEMON_RPC_SHELL(poll, handle_poll)
DAEMON_RPC_SHELL(cancel, handle_cancel)

/* D-9：作业历史查询。tool.jobs = 列表（最新在前），tool.job = 单条
 * （与 poll 同形，按 job_id 取快照）。 */
DAEMON_RPC_SHELL(jobs, handle_jobs)
DAEMON_RPC_SHELL(job, handle_poll)

/* C-17：完成判据复核（daemon 间方法，不进入 gateway 工具目录）。 */
DAEMON_RPC_SHELL(verify, handle_verify)

static void handle_health_check(int id, airy_sock_t client_fd)
{
    reply_health(client_fd, "tool_d", g_service != NULL, id);
}

static void handle_stats(int id, airy_sock_t client_fd)
{
    TOOLRPC_REQUIRE_SERVICE(client_fd, id);
    reply_stats(client_fd, tool_service_get_stats(g_service), id);
}

static void handle_pending(cJSON *params, int id, airy_sock_t client_fd)
{
    TOOLRPC_REQUIRE_GW(params, client_fd, id);
    TOOLRPC_REQUIRE_SERVICE(client_fd, id);
    char *pending_json = svc_int_pending(g_service);
    cJSON *arr = pending_json ? cJSON_Parse(pending_json) : NULL;
    AIRY_FREE(pending_json);
    if (!arr) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Failed to list pending approvals",
                           id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddItemToObject(result, "pending", arr);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_submit(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *tid = get_string_field(params, "tool_id", NULL);
    cJSON *jparams = jsonrpc_get_object_param(params, "params");
    const char *agent_id = toolrpc_subject(params, get_string_field(params, "agent_id", NULL));
    const char *audit_id = get_string_field(params, "audit_id", NULL);
    int timeout = get_int_field(params, "timeout_sec", 0);
    int allow_dangerous = get_bool_field(params, "allow_dangerous", false);
    char job_id[TOOL_JOB_ID_MAX];
    char *params_json;
    int ret;

    JSONRPC_REQUIRE(tid && jparams, client_fd,
                    "Invalid submit params: tool_id and params required", id);
    TOOLRPC_REQUIRE_SERVICE(client_fd, id);
    TOOLRPC_REQUIRE_JOBS(client_fd, id);

    params_json = cJSON_PrintUnformatted(jparams);
    if (!params_json) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "JSON serialization failed", id);
        return;
    }

    tool_execute_request_t req = {.tool_id = tid,
                                  .params_json = params_json,
                                  .stream = 0,
                                  .agent_id = agent_id,
                                  .audit_id = audit_id,
                                  .timeout_sec = timeout,
                                  .allow_dangerous = allow_dangerous};
    ret = tooljob_submit(g_jobs, &req, timeout, job_id, sizeof(job_id));
    AIRY_FREE((void *)params_json);
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR,
                           ret == AIRY_ERR_BUSY ? "Too many running jobs" : airy_err_str(ret), id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(result, "job_id", job_id);
    cJSON_AddStringToObject(result, "state", "running");
    cJSON_AddNumberToObject(result, "timeout_sec", tooljob_clamp(timeout));
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_poll(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *job_id = get_string_field(params, "job_id", NULL);
    tool_job_info_t info;
    int ret;

    JSONRPC_REQUIRE(job_id, client_fd, "Missing job_id", id);
    TOOLRPC_REQUIRE_JOBS(client_fd, id);

    ret = tooljob_poll(g_jobs, job_id, &info);
    if (ret != 0) {
        if (ret == AIRY_ERR_NOT_FOUND)
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Job not found", id);
        else
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, airy_err_str(ret), id);
        return;
    }

    cJSON *result = tooljob_json(&info);
    tooljob_rel(&info);
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_cancel(cJSON *params, int id, airy_sock_t client_fd)
{
    const char *job_id = get_string_field(params, "job_id", NULL);
    int ret;

    JSONRPC_REQUIRE(job_id, client_fd, "Missing job_id", id);
    TOOLRPC_REQUIRE_GW(params, client_fd, id);
    TOOLRPC_REQUIRE_JOBS(client_fd, id);

    ret = tooljob_cancel(g_jobs, job_id);
    if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Job not found", id);
        return;
    }
    if (ret == AIRY_ERR_STATE_ERROR) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Job already finished", id);
        return;
    }
    if (ret != 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, airy_err_str(ret), id);
        return;
    }

    cJSON *result = cJSON_CreateObject();
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddStringToObject(result, "job_id", job_id);
    cJSON_AddStringToObject(result, "state", "cancelled");
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* D-9：作业历史列表。limit 缺省 20，越界夹取到存储容量。 */
static void handle_jobs(cJSON *params, int id, airy_sock_t client_fd)
{
    int limit = params ? get_int_field(params, "limit", 20) : 20;
    cJSON *arr;
    cJSON *result;

    TOOLRPC_REQUIRE_JOBS(client_fd, id);

    if (limit <= 0)
        limit = 20;
    if (limit > TOOL_JOB_SLOTS)
        limit = TOOL_JOB_SLOTS;

    arr = tooljob_list(g_jobs, limit);
    if (!arr) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "List jobs failed", id);
        return;
    }

    result = cJSON_CreateObject();
    if (!result) {
        cJSON_Delete(arr);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    cJSON_AddNumberToObject(result, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(result, "jobs", arr);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

static void handle_approve(cJSON *params, int id, airy_sock_t client_fd)
{
    TOOLRPC_REQUIRE_GW(params, client_fd, id);
    TOOLRPC_REQUIRE_SERVICE(client_fd, id);
    const char *request_id = get_string_field(params, "request_id", NULL);
    const char *decision = get_string_field(params, "decision", NULL);
    JSONRPC_REQUIRE(request_id && decision, client_fd, "request_id and decision required", id);
    int ret = svc_int_resolve(g_service, request_id, decision);
    if (ret == 0) {
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "resolved", true);
        cJSON_AddStringToObject(result, "request_id", request_id);
        cJSON_AddStringToObject(result, "decision", decision);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        SVC_LOG_INFO("P0: tool.approve resolved request_id=%s decision=%s", request_id, decision);
    } else if (ret == AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS, "Approval request not found", id);
    } else if (ret == AIRY_ERR_INVALID_PARAM) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS,
                           "Invalid decision (allow/always/deny)", id);
    } else {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Failed to resolve approval", id);
    }
}

/* N-9：审批干跑。返回 {"needed":bool,"timeout_ms":n}——needed=true 表示
 * 这次调用会走到交互等待且交互已启用，调用方应先把凭据亮给界面、再带
 * approval_request_id 提交真实执行；false（含工具不存在）表示无等待窗口，
 * 真实执行仍会经审批门 fail-closed。params 与真实执行同形，干跑才与
 * 后续审批判定一致。 */
static void rpc_appr_probe(cJSON *params, int id, airy_sock_t client_fd)
{
    TOOLRPC_REQUIRE_SERVICE(client_fd, id);
    const char *tid = get_string_field(params, "tool_id", NULL);
    cJSON *jparams = params ? cJSON_GetObjectItemCaseSensitive(params, "params") : NULL;
    const char *agent_id = toolrpc_subject(params, get_string_field(params, "agent_id", NULL));
    int allow_dangerous = get_bool_field(params, "allow_dangerous", false);
    JSONRPC_REQUIRE(tid && jparams && cJSON_IsObject(jparams), client_fd,
                    "Invalid probe params: tool_id and params required", id);

    char *params_json = cJSON_PrintUnformatted(jparams);
    if (!params_json) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "JSON serialization failed", id);
        return;
    }
    char *probe = tool_approval_probe(g_service, tid, params_json, agent_id,
                                              allow_dangerous);
    AIRY_FREE((void *)params_json);
    if (!probe) {
        cJSON *result = cJSON_CreateObject();
        if (!result) {
            JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
            return;
        }
        cJSON_AddBoolToObject(result, "needed", false);
        cJSON_AddNumberToObject(result, "timeout_ms", 0);
        JSONRPC_SEND_SUCCESS(client_fd, result, id);
        return;
    }
    cJSON *result = cJSON_Parse(probe);
    AIRY_FREE(probe);
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Probe serialization failed", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* C-17：完成判据复核。只读取证，逐项回传 {expect, actual, pass}；不注册
 * 工具、不改审批状态，因此无需 TOOLRPC_REQUIRE_SERVICE（判据复核与工具
 * 目录解耦，daemon 间直连可独立于服务装配顺序）。 */
static void handle_verify(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *criteria = params ? cJSON_GetObjectItemCaseSensitive(params, AIRY_VK_CRITERIA) : NULL;
    int timeout_ms = params ? get_int_field(params, AIRY_VK_TIMEOUT_MS, 0) : 0;
    cJSON *result = tool_verify_run(criteria, timeout_ms);
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "Out of memory", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}
