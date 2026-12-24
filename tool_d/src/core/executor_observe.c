// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file executor_observe.c
 * @brief 工具执行观测、失败归因与内置工具分派实现。
 *
 * 承接执行结果事件、调用级结构化日志、结果字段收敛、退出态映射与内置
 * 工具派发；执行主链与审批/沙箱编排保留在 executor.c。
 */

#include "airy_memory.h"
#include "error.h"
#include "core/executor_budget.h"
#include "core/executor_internal.h"
#include "daemon_metric.h"
#include "platform_process.h"
#include "builtin/builtin.h"
#include "svc_logger.h"
#include "hall_event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <cjson/cJSON.h>

/* 执行链事件（2.8b）：工具执行结果 → result 事件。best-effort，写失败
 * 绝不影响工具结果返回。task 分组键取调用 agent（无则工具 id）。
 * 内置工具（builtin:xxx）与外部 execvp 两条路径共用，保证所有真实执行
 * 都进入事件流单一真相源。 */
void tool_hall_emit_result(const tool_metadata_t *meta, const char *caller_agent,
                           const tool_result_t *result)
{
    const char *evt_task =
        (caller_agent && caller_agent[0]) ? caller_agent :
                                            (meta->id && meta->id[0] ? meta->id : "tools");
    cJSON *evt = cJSON_CreateObject();
    if (!evt)
        return;
    cJSON_AddStringToObject(evt, "event", "tool_result");
    cJSON_AddStringToObject(evt, "tool", meta->id ? meta->id : "");
    cJSON_AddStringToObject(evt, "name", meta->name ? meta->name : "");
    cJSON_AddNumberToObject(evt, "success", tool_result_ok(result) ? 1 : 0);
    cJSON_AddNumberToObject(evt, "err_code", (double)result->err_code);
    cJSON_AddNumberToObject(evt, "exit_code", (double)result->exit_code);
    cJSON_AddNumberToObject(evt, "duration_ms", (double)result->duration_ms);
    if (result->error && result->error[0])
        cJSON_AddStringToObject(evt, "error", result->error);
    char *s = cJSON_PrintUnformatted(evt);
    if (s) {
        (void)hall_evt_write(evt_task, "result", meta->id, s);
        cJSON_free(s);
    }
    cJSON_Delete(evt);
}

/* 参数摘要：超长截断并压成单行（换行会破坏日志记录结构）。 */
static void call_log_params(char *params, size_t cap, const char *params_json)
{
    size_t plen = params_json ? strlen(params_json) : 0;
    if (plen >= cap) {
        __builtin_memcpy(params, params_json, cap - 5);
        __builtin_memcpy(params + cap - 5, "...", 4);
        params[cap - 1] = '\0';
    } else if (plen > 0) {
        __builtin_memcpy(params, params_json, plen + 1);
    } else {
        params[0] = '\0';
    }
    for (char *q = params; *q; q++)
        if (*q == '\n' || *q == '\r')
            *q = ' ';
}

/* 结果状态短标签。 */
static const char *call_log_status(const tool_result_t *result)
{
    if (!result)
        return "?";
    switch (result->failure_class) {
    case TOOL_RESULT_CLASS_SUCCESS:
        return tool_result_ok(result) ? "success" : "fail";
    case TOOL_RESULT_CLASS_NORMAL_FAIL:
        return "fail";
    case TOOL_RESULT_CLASS_RESPOND_TO_MODEL:
        return "respond";
    default:
        return "fatal";
    }
}

/* P1-2 工具调用级日志（可观测性）：每次工具执行输出一条结构化调用记录，
 * 含调用方 agent / 工具名 / 参数摘要 / 耗时 / 结果状态。用于 CLI 与日志
 * 分析定位"任务执行链路"（哪个 agent 调了什么工具、成功与否、耗时）。 */
void tool_call_log(const tool_metadata_t *meta, const char *caller_agent,
                   const char *params_json, const tool_result_t *result)
{
    char params[192];
    call_log_params(params, sizeof(params), params_json);
    const char *st = call_log_status(result);
    const char *err = (result && result->error && result->error[0]) ? result->error : NULL;
    SVC_LOG_INFO("[tool] call agent=%s tool=%s dur=%ums status=%s exit=%d params=%s%s%s",
                 caller_agent ? caller_agent : "?", meta->name ? meta->name : "?",
                 result ? result->duration_ms : 0u, st, result ? result->exit_code : -1,
                 params, err ? " err=" : "", err ? err : "");
    dm_metric_add("airy_tool_call_total", 1.0, "count");
}

/* Every rejection path fills the same result fields. msg transfers to result. */
int tool_fail(tool_result_t *result, char *msg, tool_result_class_t cls, int err)
{
    result->err_code = (err < 0) ? err : AIRY_ERR_GENERIC_FAIL;
    result->output = AIRY_STRDUP("");
    result->error = msg;
    result->exit_code = -1;
    result->failure_class = cls;
    return err;
}

/* Trim the capture buffer; a failed realloc keeps the oversized block. */
char *tool_shrink(char *buffer, size_t cap_size)
{
    size_t actual_len = strlen(buffer);
    char *shrunk = (actual_len + 1 < cap_size)
                       ? (char *)AIRY_REALLOC(buffer, actual_len + 1)
                       : NULL;
    return shrunk ? shrunk : buffer;
}

/* Map exec_result onto the record: 0 is success, -1 execvp failed, -2 the
 * budget expired, anything below that a terminating signal. */
void tool_set_exit(tool_executor_t *exec, tool_result_t *result, int ret,
                   uint32_t timeout_ms, const char *exe)
{
    const char *name = exe ? exe : "NULL";
    char msg[256];

    if (ret == 0) {
        result->err_code = AIRY_OK;
        result->exit_code = 0;
        result->failure_class = TOOL_RESULT_CLASS_SUCCESS;
        /* P2: keep the counter update under exec->lock (as the builtin branch
         * does) - it was racing with concurrent tool invocations. */
        airy_mtx_lock(&exec->lock);
        exec->success_count++;
        airy_mtx_unlock(&exec->lock);
        return;
    }

    result->err_code = AIRY_ERR_GENERIC_FAIL;
    result->exit_code = ret;
    if (ret == -1) {
        SVC_LOG_ERROR("tool_executor_run: failed to start command '%s'", name);
        if (result->output && result->output[0])
            SVC_LOG_ERROR("tool_executor_run: start-fail stderr: %.200s", result->output);
        result->error = AIRY_STRDUP("Failed to execute command: execvp failed");
        result->failure_class = TOOL_RESULT_CLASS_RESPOND_TO_MODEL;
        return;
    }
    if (ret == -2) {
        SVC_LOG_ERROR("tool_executor_run: command timed out after %u ms (executable=%s)",
                      timeout_ms, name);
        result->error = AIRY_STRDUP("Command timed out");
        result->err_code = AIRY_ERR_TIMEOUT;
        result->exit_code = -1;
        result->failure_class = TOOL_RESULT_CLASS_NORMAL_FAIL;
        return;
    }
    if (ret == AIRY_PROCESS_RC_CANCELED) {
        /* O-1：取消不是「信号 3 杀死」。子进程已被终止，结果按取消上报，
         * 作业句柄据此映射 TOOL_JOB_CANCELLED 且不覆盖客户端已写入的终态。 */
        SVC_LOG_INFO("tool_executor_run: command cancelled (executable=%s)", name);
        result->error = AIRY_STRDUP("Command cancelled by request");
        result->err_code = AIRY_ERR_CANCELED;
        result->exit_code = -1;
        result->failure_class = TOOL_RESULT_CLASS_NORMAL_FAIL;
        return;
    }
    if (ret > 0) {
        SVC_LOG_ERROR("tool_executor_run: command failed with exit code %d (executable=%s)", ret,
                      name);
        if (result->output && result->output[0])
            SVC_LOG_ERROR("tool_executor_run: child stderr: %.200s", result->output);
        snprintf(msg, sizeof(msg), "Command exited with code %d", ret);
    } else {
        SVC_LOG_ERROR("tool_executor_run: command killed by signal %d (executable=%s)", -ret, name);
        snprintf(msg, sizeof(msg), "Command killed by signal %d", -ret);
    }
    result->error = AIRY_STRDUP(msg);
    result->failure_class = TOOL_RESULT_CLASS_NORMAL_FAIL;
}

/* Builtin tools (builtin:xxx) dispatch in-process after approval; each one
 * honours the per-tool budget (fs_grep once stalled a worker for 158s). */
int tool_builtin_exec(tool_executor_t *exec, const tool_metadata_t *meta,
                      const char *params_json, tool_result_t *result, time_t start_time)
{
    int rc = tool_builtin_run(meta->id, params_json, executor_budget_ms(exec, meta), result);
    result->duration_ms = (uint32_t)((time(NULL) - start_time) * 1000);
    if (rc == 0 && tool_result_ok(result)) {
        result->failure_class = TOOL_RESULT_CLASS_SUCCESS;
        airy_mtx_lock(&exec->lock);
        exec->success_count++;
        airy_mtx_unlock(&exec->lock);
    } else {
        result->failure_class = TOOL_RESULT_CLASS_NORMAL_FAIL;
    }
    return rc;
}
