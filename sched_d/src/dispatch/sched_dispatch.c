// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sched_dispatch.c
 * @brief Scheduler daemon - real dispatch (agent_d interaction) domain.
 * @details Implements the P2.2 real dispatch chain over agent_d's Unix
 *          socket (spawn + invoke + terminate) and the sched_dispatch_executor
 *          callback injected into the scheduler service. The caller-supplied
 *          timeout_ms (node/graph budget, 0 = env default) is split across
 *          spawn and invoke; exhausting it returns AIRY_ERR_TIMEOUT so the
 *          node reaches a reported terminal state instead of hanging.
 *          sched_dispatch_executor was promoted from static when main.c was
 *          split by functional domain (main.c passes it to
 *          sched_service_set_executor; declaration in sched_daemon_internal.h);
 *          the dispatch helpers remain static here.
 */

#include "airy_memory.h"
#include "error.h"
#include "daemon_rpc_client.h"
#include "platform.h"
#include "sched_daemon_internal.h"
#include "svc_logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cjson/cJSON.h>

typedef struct {
    char *agent_id;
    char *output;
} sched_dispatch_result_t;
static int sched_dispatch_enabled(void);
static int sched_dispatch_task(const char *role, const char *task_description,
                               const char *workspace_dir, const char *request_id,
                               uint32_t budget_ms, sched_dispatch_result_t *out_result);

static int sched_dispatch_enabled(void)
{
    const char *env = getenv("AIRY_SCHED_DISPATCH");
    return !(env && env[0] != '\0' && strcmp(env, "0") == 0);
}

static void agent_socket(char *buf, size_t size)
{
    const char *env = getenv("AIRY_SCHED_AGENT_SOCK");
    if (env && env[0] != '\0') {
        snprintf(buf, size, "%s", env);
    } else {
        snprintf(buf, size, "%s/agent.sock", airy_runtime_dir());
    }
}

/* Transport default used when the caller carries no budget (0). */
static uint32_t disp_default_ms(void)
{
    const char *env = getenv("AIRY_SCHED_DISPATCH_TIMEOUT_MS");
    if (env && env[0] != '\0') {
        unsigned long v = strtoul(env, NULL, 10);
        if (v > 0)
            return (uint32_t)v;
    }
    return 300000;
}

/* Remaining budget of one dispatch (ms). budget_ms==0 falls back to the
 * transport default; a non-zero budget that is already used up returns 0 so
 * the caller can report AIRY_ERR_TIMEOUT instead of issuing a doomed RPC.
 * Spawn and invoke share this deadline. */
uint32_t sched_disp_left(uint32_t budget_ms, uint64_t t0)
{
    if (budget_ms == 0)
        return disp_default_ms();
    /* 预算计时必须单调：墙钟被 NTP/手动校时会跳变，导致剩余预算
     * 变成极大值或负数（转 uint32 后超长等待）。 */
    uint64_t used = airy_time_ms() - t0;
    return used >= budget_ms ? 0 : (uint32_t)(budget_ms - used);
}

/*
 * P2.2 real dispatch: after scheduling picks a role, call agent.spawn +
 * agent.invoke over agent_d's Unix socket so the real Agent child process
 * (Python runner -> LLM) for that role executes the task and returns real
 * output. On failure, *out_result is not set and a non-zero error code is
 * returned — the caller must report it faithfully; fake data must never
 * substitute for real execution (following the gateway syscall_router
 * agent.sock call pattern).
 */
/* 调一次 agent.sock RPC 并取回顶层字符串字段的堆副本；任一环节失败返回
 * 非零错误码，*out 保持 NULL。 */
static int disp_call_str(const char *sock, const char *method, const char *params,
                         const char *field, uint32_t wait_ms, char **out)
{
    char *res = NULL;
    int rc = daemon_rpc_call(sock, method, params, &res, wait_ms);
    if (rc != AIRY_SUCCESS || !res) {
        SVC_LOG_ERROR("sched dispatch: agent.%s failed (rc=%d, wait_ms=%u)", method, rc, wait_ms);
        AIRY_FREE(res);
        /* 超时是节点级终态的依据，不能在传输层被折叠成 SVC_NOT_READY。 */
        return (rc == AIRY_ERR_TIMEOUT || rc == AIRY_ERR_EXEC_TIMEOUT) ? rc :
                                                                            AIRY_ERR_SVC_NOT_READY;
    }

    cJSON *root = cJSON_Parse(res);
    AIRY_FREE(res);
    if (!root) {
        SVC_LOG_ERROR("sched dispatch: agent.%s result parse failed", method);
        return AIRY_ERR_PARSE_ERROR;
    }
    /* 失败载荷不因成功信封而放行：success=false 即终态失败，output 里的
     * 文本不得作为下游节点的结果。 */
    int failed = cJSON_IsFalse(cJSON_GetObjectItem(root, "success"));
    cJSON *v = cJSON_GetObjectItem(root, field);
    *out = (!failed && cJSON_IsString(v) && v->valuestring) ? AIRY_STRDUP(v->valuestring) : NULL;
    cJSON_Delete(root);
    if (!*out) {
        SVC_LOG_ERROR("sched dispatch: agent.%s failed or has no %s", method, field);
        return failed ? AIRY_ERR_EXEC_FAIL : AIRY_ERR_STATE_ERROR;
    }
    return AIRY_SUCCESS;
}

/* 尽力回收 agent 进程：失败只告警，不影响已取回的任务输出。回收是清理动作，
 * 用短固定上限，避免一个僵死 agent 把 worker 拖到传输默认超时。 */
#define SCHED_DISP_KILL_MS 2000

static void disp_notify(const char *sock, const char *method, const char *key,
                        const char *val, uint32_t wait_ms)
{
    cJSON *params = cJSON_CreateObject();
    if (!params)
        return;
    cJSON_AddStringToObject(params, key, val);
    char *text = cJSON_PrintUnformatted(params);
    cJSON_Delete(params);
    if (!text)
        return;
    char *res = NULL;
    int rc = daemon_rpc_call(sock, method, text, &res, wait_ms);
    AIRY_FREE(text);
    AIRY_FREE(res);
    if (rc != AIRY_SUCCESS)
        SVC_LOG_WARN("sched dispatch: agent.%s failed (%s=%s, rc=%d)", method, key, val, rc);
}

static char *disp_invoke_req(const char *agent_id, const char *task_description,
                             const char *workspace_dir, const char *request_id)
{
    cJSON *invoke = cJSON_CreateObject();
    if (!invoke)
        return NULL;
    cJSON_AddStringToObject(invoke, "agent_id", agent_id);
    cJSON_AddStringToObject(invoke, "input", task_description ? task_description : "");
    if (workspace_dir && workspace_dir[0])
        cJSON_AddStringToObject(invoke, "workspace_dir", workspace_dir);
    /* Register the invoke under the scheduler's request id for agent.cancel. */
    if (request_id && request_id[0])
        cJSON_AddStringToObject(invoke, "request_id", request_id);
    char *text = cJSON_PrintUnformatted(invoke);
    cJSON_Delete(invoke);
    return text;
}

static int sched_dispatch_task(const char *role, const char *task_description,
                               const char *workspace_dir, const char *request_id,
                               uint32_t budget_ms, sched_dispatch_result_t *out_result)
{
    if (!role || !out_result)
        return AIRY_ERR_INVALID_PARAM;

    const uint64_t t0 = airy_time_ms();
    char sock[AIRY_PATH_MAX];
    agent_socket(sock, sizeof(sock));

    /* B7：不硬编码 language——未声明时由 agent_d 缺省兜底（python）。 */
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "role", role);
    char *spec_str = cJSON_PrintUnformatted(spec);
    cJSON_Delete(spec);

    cJSON *spawn = cJSON_CreateObject();
    if (spec_str)
        cJSON_AddStringToObject(spawn, "agent_spec", spec_str);
    char *spawn_str = spec_str ? cJSON_PrintUnformatted(spawn) : NULL;
    cJSON_Delete(spawn);
    AIRY_FREE(spec_str);

    const int oom_rc = AIRY_ERR_OUT_OF_MEMORY;
    char *agent_id = NULL;
    int rc = oom_rc;
    if (spawn_str) {
        uint32_t wait = sched_disp_left(budget_ms, t0);
        rc = wait > 0 ? disp_call_str(sock, "spawn", spawn_str, "agent_id", wait, &agent_id) :
                        AIRY_ERR_TIMEOUT;
    }
    AIRY_FREE(spawn_str);
    if (rc != AIRY_SUCCESS)
        return rc;
    /* 空 agent_id 视同缺失：后续 invoke 无从定位目标进程。 */
    if (!agent_id[0]) {
        AIRY_FREE(agent_id);
        return AIRY_ERR_STATE_ERROR;
    }

    char *invoke_str = disp_invoke_req(agent_id, task_description, workspace_dir, request_id);

    char *output = NULL;
    rc = oom_rc;
    if (invoke_str) {
        uint32_t wait = sched_disp_left(budget_ms, t0);
        rc = wait > 0 ? disp_call_str(sock, "invoke", invoke_str, "output", wait, &output) :
                        AIRY_ERR_TIMEOUT;
    }
    AIRY_FREE(invoke_str);
    if (rc != AIRY_SUCCESS) {
        /* invoke 失败/超时同样回收 agent 进程，否则超时路径会留下孤儿进程。 */
        disp_notify(sock, "terminate", "agent_id", agent_id, SCHED_DISP_KILL_MS);
        AIRY_FREE(agent_id);
        return rc;
    }

    disp_notify(sock, "terminate", "agent_id", agent_id, SCHED_DISP_KILL_MS);
    out_result->agent_id = agent_id;
    out_result->output = output;
    SVC_LOG_INFO("sched dispatch: role=%s agent=%s dispatched (output_len=%zu)", role, agent_id,
                 strlen(output));
    return AIRY_SUCCESS;
}

/*
 * Task execution callback (injected into sched_service, called by the worker
 * thread): reuses the real chain of sched_dispatch_task (agent selection is
 * already done by sched_service; here spawn+invoke+terminate run for the
 * selected role).
 */
int sched_dispatch_executor(const char *agent_id, const char *task_description,
                            const char *workspace_dir, const char *request_id,
                            uint32_t timeout_ms, char **out_output)
{

    if (!sched_dispatch_enabled()) {
        SVC_LOG_WARN("sched dispatch disabled (AIRY_SCHED_DISPATCH=0), task not executed");
        return AIRY_ERR_NOT_SUPPORTED;
    }

    sched_dispatch_result_t dispatch = {0};
    int dret = sched_dispatch_task(agent_id, task_description, workspace_dir, request_id,
                                   timeout_ms, &dispatch);
    if (dret != AIRY_SUCCESS || !dispatch.output || !dispatch.agent_id) {
        AIRY_FREE(dispatch.agent_id);
        AIRY_FREE(dispatch.output);
        return dret;
    }
    *out_output = dispatch.output;
    AIRY_FREE(dispatch.agent_id);
    return AIRY_SUCCESS;
}

/* Cancellation down-probe (B6-08): forward DAG cancel to agent.cancel, which
 * kills the child (SIGTERM group, SIGKILL on deadline). */
int sched_cancel_op(const char *request_id)
{
    if (!request_id || !request_id[0])
        return AIRY_ERR_INVALID_PARAM;
    char sock[AIRY_PATH_MAX];
    agent_socket(sock, sizeof(sock));
    disp_notify(sock, "cancel", "request_id", request_id, SCHED_DISP_KILL_MS);
    return AIRY_SUCCESS;
}
