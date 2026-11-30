// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
#include "error.h"
/**
 * @file executor.c
 * @brief Tool-executor implementation (production-grade process management).
 * @details Real tool execution based on popen/pclose, supporting timeout,
 *          output capture and error handling.
 */

/* Sandbox public API (airy_sandbox_t, permission_type_t,
 * airy_sandbox_create_default, airy_sandbox_invoke, etc.) */
#include "airy_sandbox.h"

#include "syscalls.h"
#include "cancel_token.h"
#include "platform_process.h"
#include "daemon_errors.h"
#include "daemon_security.h"
#include "core/executor.h"
#include "core/executor_budget.h"
#include "core/executor_run.h"
#include "core/executor_gate.h"
#include "job/tool_audit.h"
#include "builtin/builtin.h"
#include "daemon_platform_ext.h"
#include "svc_logger.h"
#include "hall_event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <cjson/cJSON.h>

#ifndef _WIN32
#include <sys/wait.h>
#endif

/* Concurrency ownership note: tool concurrency is bounded solely by the
 * executor pool (worker cap + queue + per-tool wait budget). Tools run
 * concurrently across sessions; serialization would reintroduce the
 * "one slow tool stalls all sessions" failure mode (R1-a). */

struct tool_executor {
    tool_executor_config_t manager;
    airy_mtx_t lock;
    uint64_t total_executions;
    uint64_t success_count;

    /* Approval gate (approval domain injected via set_gate). NULL =
     * fail-closed. The two-tier fail-closed security architecture:
     *   - gate: policy approval based on tool metadata and params
     *   - sandbox: permission/quota/audit interception based on syscall
     * When either is NULL, tool_executor_run refuses to execute any tool. */
    approval_gate_t *gate;
    airy_sandbox_t *sandbox;
};

tool_executor_t *tool_executor_create(const tool_executor_config_t *cfg)
{
    tool_executor_config_t local_cfg;
    if (!cfg) {
        __builtin_memset(&local_cfg, 0, sizeof(local_cfg));
        local_cfg.timeout_sec = 30;
        cfg = &local_cfg;
    }

    tool_executor_t *exec = (tool_executor_t *)AIRY_CALLOC(1, sizeof(tool_executor_t));
    if (!exec) {
        SVC_LOG_ERROR("tool_executor_create: calloc failed for executor");
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    exec->manager = *cfg;
    if (exec->manager.timeout_sec == 0) {
        exec->manager.timeout_sec = 30;
    }
    if (airy_mtx_init(&exec->lock) != 0) {
        SVC_LOG_ERROR("tool_executor_create: mutex init failed");
        AIRY_FREE(exec);
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }
    exec->total_executions = 0;
    exec->success_count = 0;
    exec->gate = NULL;
    exec->sandbox = NULL;

    /* Initialize the tool execution sandbox.
     *
     * Design notes:
     * - sandbox is a mandatory security layer (not an optional enhancement),
     *   unlike approval_ctx. NULL approval_ctx denies fail-closed; NULL
     *   sandbox likewise denies fail-closed.
     * - On creation failure exec->sandbox stays NULL and tool_executor_run
     *   refuses to execute any tool.
     * - airy_sandbox_manager_init is idempotent; repeated calls are safe
     *   (process-level singleton).
     * - Explicitly add the PERM_ALLOW SYS_TOOL_EXECUTE rule to make the intent
     *   clear (allowed by default anyway), for auditability and forward
     *   compatibility with future default-policy changes. */
    airy_err_t sb_init = airy_sandbox_manager_init();
    if (sb_init != AIRY_SUCCESS) {
        SVC_LOG_WARN("sandbox_manager_init failed (rc=%d) — tools will be fail-closed",
                     (int)sb_init);
    } else {
        airy_err_t sb_create = airy_sandbox_create_default("tool_d", "tool_d", &exec->sandbox);
        if (sb_create != AIRY_SUCCESS || !exec->sandbox) {
            SVC_LOG_ERROR(
                "sandbox_create_default failed (rc=%d) — tools will be fail-closed",
                (int)sb_create);
            exec->sandbox = NULL;
        } else {
            airy_err_t sb_rule =
                airy_sandbox_add_rule(exec->sandbox, SYS_TOOL_EXECUTE, PERM_ALLOW, NULL);
            if (sb_rule != AIRY_SUCCESS) {
                SVC_LOG_WARN("sandbox_add_rule(SYS_TOOL_EXECUTE, ALLOW) failed (rc=%d)",
                             (int)sb_rule);
            }
            SVC_LOG_INFO("Sandbox initialized for tool executor (allow SYS_TOOL_EXECUTE)");
        }
    }

    return exec;
}

tool_executor_t *tool_executor_create_ex(const tool_executor_config_t *ecfg)
{
    return tool_executor_create(ecfg);
}

static int executor_timeout_sec(const tool_executor_t *exec)
{
    /* create 时 0 已回退为默认值，此处仅防御空指针 */
    return (exec && exec->manager.timeout_sec > 0) ? exec->manager.timeout_sec : 30;
}

uint32_t executor_budget_ms(const tool_executor_t *exec, const tool_metadata_t *meta)
{
    /* R1-a 单点 deadline：per-tool 元数据优先，未声明回退 executor 默认。
     * 内置路径、外部 execvp 路径与池等待预算共用本函数——此前外部路径只取
     * manager 默认而池按 max(meta, manager) 等待，同一工具出现两套超时。 */
    int per_tool = (meta && meta->timeout_sec > 0) ? meta->timeout_sec : 0;
    int budget_sec = (per_tool > 0) ? per_tool : executor_timeout_sec(exec);
    return (uint32_t)budget_sec * 1000u;
}

int executor_max_workers(const tool_executor_t *exec)
{
    return exec ? exec->manager.max_workers : 0;
}

void tool_executor_destroy(tool_executor_t *exec)
{
    if (!exec)
        return;
    SVC_LOG_INFO("Executor destroyed: total=%llu, success=%llu",
                 (unsigned long long)exec->total_executions,
                 (unsigned long long)exec->success_count);
    /* P3.17: set_gate transfers gate ownership. Destroying the gate
     * releases the approval context, the SafetyGuard bridge and the
     * interactive manager. */
    if (exec->gate) {
        gate_destroy(exec->gate);
        exec->gate = NULL;
    }
    /* Destroy the sandbox. Note: airy_sandbox_manager_destroy
     * is NOT called because the manager is a process-level singleton possibly
     * shared by other executors; its lifecycle is managed by process exit or
     * explicit cleanup. */
    if (exec->sandbox) {
        airy_sandbox_destroy(exec->sandbox);
        exec->sandbox = NULL;
    }

    airy_mtx_destroy(&exec->lock);
    AIRY_FREE(exec);
}

void exec_set_gate(tool_executor_t *exec, approval_gate_t *gate)
{
    if (!exec) {
        return;
    }
    airy_mtx_lock(&exec->lock);
    exec->gate = gate;
    airy_mtx_unlock(&exec->lock);
    if (gate) {
        SVC_LOG_INFO("Approval gate attached to executor");
    }
}

/* 执行链事件（2.8b）：工具执行结果 → result 事件。best-effort，写失败
 * 绝不影响工具结果返回。task 分组键取调用 agent（无则工具 id）。
 * 内置工具（builtin:xxx）与外部 execvp 两条路径共用，保证所有真实执行
 * 都进入事件流单一真相源。 */
static void tool_hall_emit_result(const tool_metadata_t *meta, const char *caller_agent,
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
static void tool_call_log(const tool_metadata_t *meta, const char *caller_agent,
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
}

/* Every rejection path fills the same result fields. msg transfers to result. */
static int tool_fail(tool_result_t *result, char *msg, tool_result_class_t cls, int err)
{
    result->err_code = (err < 0) ? err : AIRY_ERR_GENERIC_FAIL;
    result->output = AIRY_STRDUP("");
    result->error = msg;
    result->exit_code = -1;
    result->failure_class = cls;
    return err;
}

/* Trim the capture buffer; a failed realloc keeps the oversized block. */
static char *tool_shrink(char *buffer, size_t cap_size)
{
    size_t actual_len = strlen(buffer);
    char *shrunk = (actual_len + 1 < cap_size)
                       ? (char *)AIRY_REALLOC(buffer, actual_len + 1)
                       : NULL;
    return shrunk ? shrunk : buffer;
}

/* Map exec_result onto the record: 0 is success, -1 execvp failed, -2 the
 * budget expired, anything below that a terminating signal. */
static void tool_set_exit(tool_executor_t *exec, tool_result_t *result, int ret,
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
static int tool_builtin_exec(tool_executor_t *exec, const tool_metadata_t *meta,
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

int tool_executor_run(tool_executor_t *exec, const tool_metadata_t *meta, const char *params_json,
                      const char *agent_id, tool_result_t **out_result)
{
    return tool_executor_run_ex(exec, meta, params_json, agent_id, 0, NULL, out_result);
}

/* agent_id 空串视作未声明调用方（走工具默认主体）。 */
static const char *exec_caller(const char *agent_id)
{
    return (agent_id && agent_id[0]) ? agent_id : NULL;
}

static int exec_has_executable(const tool_metadata_t *meta)
{
    return meta->executable && meta->executable[0];
}

/* 审批闸门：fail-closed，未允许即返回授权错误（deny_reason 由闸门填充）。 */
static airy_err_t exec_gate_check(tool_executor_t *exec, const tool_metadata_t *meta,
                                  const char *params_json, const char *caller_agent,
                                  int allow_dangerous, const char *approval_request_id,
                                  tool_result_t *result, char **deny_reason)
{
    approval_gate_verdict_t verdict =
        gate_ask_ex_id(exec->gate, caller_agent, meta, params_json, allow_dangerous,
                       approval_request_id, result->approval, sizeof(result->approval),
                       deny_reason);
    return verdict == APPROVAL_GATE_ALLOWED ? AIRY_OK : AIRY_ERR_PERMISSION_DENIED;
}

approval_gate_verdict_t tool_exec_gate_probe(tool_executor_t *exec, const tool_metadata_t *meta,
                                             const char *params_json, const char *agent_id,
                                             int allow_dangerous, uint64_t *out_timeout_ms)
{
    return gate_probe(exec ? exec->gate : NULL, exec_caller(agent_id), meta, params_json,
                      allow_dangerous, out_timeout_ms);
}

/* argv: executable + 可选 params（单参数传入，无 shell 注入面）。 */
static void exec_build_argv(const tool_metadata_t *meta, const char *params_json,
                            const char **argv)
{
    int arg_count = 0;
    argv[arg_count++] = meta->executable;
    if (params_json && params_json[0] != '\0')
        argv[arg_count++] = params_json;
    argv[arg_count] = NULL;
}

/* 经沙箱执行（三层拦截）；失败时释放 output 并回填 deny_msg。 */
static airy_err_t exec_sandbox_run(tool_executor_t *exec, const tool_metadata_t *meta,
                                   const char *const *argv, char *output_buffer, size_t cap_size,
                                   uint32_t timeout_ms, airy_cancel_token_t *cancel_token,
                                   char **output, int *exec_result, const char **deny_msg)
{
    *deny_msg = NULL;
    if (!exec->sandbox) {
        SVC_LOG_ERROR("sandbox is NULL — tool execution DENIED (fail-closed). "
                      "Sandbox initialization failed during executor creation.");
        AIRY_FREE(output_buffer);
        *output = NULL;
        *deny_msg = "Sandbox not configured (initialization failed)";
        return AIRY_EPERM;
    }

    tool_execute_args_t targs = {.executable = meta->executable,
                                 .argv = (char *const *)argv,
                                 .timeout_ms = timeout_ms,
                                 .output_buffer = output_buffer,
                                 .cap_size = cap_size,
                                 .exec_result = 0,
                                 .cancel_token = cancel_token};
    void *invoke_args[1] = {&targs};
    void *sb_out_result = NULL;
    airy_err_t sb_ret =
        airy_sandbox_invoke(exec->sandbox, SYS_TOOL_EXECUTE, invoke_args, 1, &sb_out_result);
    if (sb_ret != AIRY_SUCCESS) {
        SVC_LOG_ERROR("sandbox denied tool '%s' execution (rc=%d) — fail-closed",
                      meta->name ? meta->name : "?", (int)sb_ret);
        AIRY_FREE(output_buffer);
        *output = NULL;
        *deny_msg = "Tool execution denied by sandbox (permission/quota/state)";
        return AIRY_EPERM;
    }
    (void)sb_out_result;
    *exec_result = targs.exec_result;
    return AIRY_OK;
}

static int executor_run_impl(tool_executor_t *exec, const tool_metadata_t *meta,
                             const char *params_json, const char *agent_id, int allow_dangerous,
                             const char *approval_request_id, airy_cancel_token_t *cancel_token,
                             tool_result_t **out_result)
{
    if (!exec || !meta || !out_result) {
        SVC_LOG_ERROR("tool_executor_run: NULL parameter (exec/meta/out_result)");
        return AIRY_ERR_INVALID_PARAM;
    }

    const char *caller_agent = exec_caller(agent_id);
    const char *tool_id = meta->id ? meta->id : "?";

    *out_result = NULL;

    tool_result_t *result = (tool_result_t *)AIRY_CALLOC(1, sizeof(tool_result_t));
    if (!result) {
        SVC_LOG_ERROR("tool_executor_run: calloc failed for result");
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    airy_mtx_lock(&exec->lock);
    exec->total_executions++;
    airy_mtx_unlock(&exec->lock);
    time_t start_time = time(NULL);

    /* D-9：沙箱层级随结果透出；降级（Landlock 不可用）必须告警留痕。 */
    snprintf(result->sandbox, sizeof(result->sandbox), "%s", tool_audit_sbox());
    if (strcmp(result->sandbox, "degraded") == 0)
        SVC_LOG_WARN("sandbox degraded: Landlock unavailable, tool '%s' runs with reduced "
                     "isolation",
                     tool_id);

    if (!exec_has_executable(meta)) {
        SVC_LOG_ERROR("tool_executor_run: no executable specified in tool metadata (id=%s)",
                      tool_id);
        *out_result = result;
        return tool_fail(result, AIRY_STRDUP("No executable specified in tool metadata"),
                         TOOL_RESULT_CLASS_RESPOND_TO_MODEL, AIRY_ERR_INVALID_PARAM);
    }

    /* Execute directly via execvp (no shell), no SEC-011 shell
     * metacharacter check needed. params_json is passed as a single argv
     * element to the tool, which parses the JSON itself. */

    /* ── Cupolas SafetyGuard -> tool_d tool approval ──
     * Fail-closed: refuse execution when no approval gate is attached.
     * Legacy code `if (exec->approval_ctx)` skipped approval and executed
     * when the gate was not set, equivalent to the security system being
     * disabled — violating the zero-debt security principle.
     * Fix: gate unset = security system not configured = refuse execution
     * (fail-closed). service.c injects a default approval gate right after
     * creating the executor. The full approval flow (static ACL, SafetyGuard
     * chain, interactive escalation) lives behind the gate. */
    if (!exec->gate) {
        SVC_LOG_ERROR("approval gate is NULL — tool execution DENIED (fail-closed). "
                      "Call exec_set_gate() before executing tools.");
        *out_result = result;
        return tool_fail(result,
                         AIRY_STRDUP("Safety approval system not configured (approval gate is NULL)"),
                         TOOL_RESULT_CLASS_FATAL, AIRY_ERR_PERMISSION_DENIED);
    }

    {
        char *deny_reason = NULL;
        if (exec_gate_check(exec, meta, params_json, caller_agent, allow_dangerous,
                            approval_request_id, result,
                            &deny_reason) != AIRY_OK) {
            *out_result = result;
            return tool_fail(result,
                             deny_reason ? deny_reason
                                         : AIRY_STRDUP("Tool execution denied by safety guard"),
                             TOOL_RESULT_CLASS_RESPOND_TO_MODEL, AIRY_ERR_PERMISSION_DENIED);
        }
    }

    /* Builtin tools (builtin:xxx): real implementations dispatch directly
     * (fs_read/fs_write/fs_list/shell_run), already passed approval above
     * (fail-closed ACL), no external execvp process needed.
     * This path used to run unbounded — fs_grep held the
     * executor thread for 158s and stalled the DAG pipeline. Every builtin
     * now honors the per-tool metadata budget (fallback: manager default). */
    if (tool_builtin_is_builtin(meta->executable)) {
        /* O-1：内置工具走同线程执行，取消令牌经线程局部变量传给
         * builtin_proc_capture（shell/git/priv 的子进程可被真正终止）。 */
        if (cancel_token && airy_cancel_token_is_canceled(cancel_token)) {
            *out_result = result;
            return tool_fail(result, AIRY_STRDUP("Command cancelled by request"),
                             TOOL_RESULT_CLASS_NORMAL_FAIL, AIRY_ERR_CANCELED);
        }
        tool_builtin_set_cancel_token(cancel_token);
        int brc = tool_builtin_exec(exec, meta, params_json, result, start_time);
        tool_builtin_set_cancel_token(NULL);
        tool_call_log(meta, caller_agent, params_json, result);
        tool_hall_emit_result(meta, caller_agent, result);
        *out_result = result;
        return brc;
    }

    /* Build argv and execute directly via execvp (no shell),
     * eliminating command-injection risk. params_json is passed as a single
     * argv element; the tool parses it itself. */
    const char *argv[3];
    exec_build_argv(meta, params_json, argv);

    size_t cap_size = 1024 * 1024;
    char *output_buffer = (char *)AIRY_MALLOC(cap_size);
    if (!output_buffer) {
        SVC_LOG_ERROR("tool_executor_run: malloc failed for output buffer (size=%zu)", cap_size);
        result->duration_ms = (uint32_t)((time(NULL) - start_time) * 1000);
        *out_result = result;
        return tool_fail(result, AIRY_STRDUP("Memory allocation failed for output buffer"),
                         TOOL_RESULT_CLASS_FATAL, AIRY_ERR_OUT_OF_MEMORY);
    }
    output_buffer[0] = '\0';

    uint32_t timeout_ms = executor_budget_ms(exec, meta);

    /* Execute the tool through the sandbox — three layers of
     * permission/quota/audit interception.
     *
     * Two-tier fail-closed security architecture:
     * 1. SafetyGuard approval (above): policy approval based on tool metadata
     *    and params
     * 2. Sandbox interception (below): permission/quota/audit based on syscall
     *    number
     * If either layer denies, the tool does not run. NULL sandbox (init
     * failed) also denies.
     *
     * Execution path: airy_sandbox_invoke -> permission_check -> quota_check ->
     * airy_syscall_invoke -> sys_tool_execute -> airy_process_run_capture
     */
    int exec_result = 0;
    const char *deny_msg = NULL;
    airy_err_t sb_ret = exec_sandbox_run(exec, meta, argv, output_buffer, cap_size, timeout_ms,
                                         cancel_token, &output_buffer, &exec_result, &deny_msg);
    if (sb_ret != AIRY_OK) {
        result->duration_ms = (uint32_t)((time(NULL) - start_time) * 1000);
        *out_result = result;
        return tool_fail(result, AIRY_STRDUP(deny_msg), TOOL_RESULT_CLASS_FATAL, (int)sb_ret);
    }

    /* sandbox_invoke succeeded: exec_result holds the airy_process_run_capture
     * return value (0-255=exit code; -1=start failure; -2=timeout) */

    result->output = tool_shrink(output_buffer, cap_size);
    result->error = NULL;
    tool_set_exit(exec, result, exec_result, timeout_ms, meta->executable);

    result->duration_ms = (uint32_t)((time(NULL) - start_time) * 1000);

    tool_call_log(meta, caller_agent, params_json, result);
    tool_hall_emit_result(meta, caller_agent, result);

    *out_result = result;
    return AIRY_OK;
}

int tool_executor_run_ex(tool_executor_t *exec, const tool_metadata_t *meta,
                         const char *params_json, const char *agent_id, int allow_dangerous,
                         const char *approval_request_id, tool_result_t **out_result)
{
    return executor_run_impl(exec, meta, params_json, agent_id, allow_dangerous,
                             approval_request_id, NULL, out_result);
}

/* O-1：带取消令牌的执行入口。取消会终止子进程（外置 execvp 与内置
 * shell/git/priv 两条路径都支持），结果按 AIRY_ERR_CANCELED 上报。 */
int tool_executor_run_cancel(tool_executor_t *exec, const tool_metadata_t *meta,
                             const char *params_json, const char *agent_id, int allow_dangerous,
                             const char *approval_request_id, airy_cancel_token_t *cancel_token,
                             tool_result_t **out_result)
{
    return executor_run_impl(exec, meta, params_json, agent_id, allow_dangerous,
                             approval_request_id, cancel_token, out_result);
}

int tool_executor_run_async(tool_executor_t *exec, const tool_metadata_t *meta,
                            const char *params_json, const char *agent_id,
                            tool_execute_callback_t callback, void *user_data,
                            tool_result_t **out_result)
{
    if (!exec || !meta) {
        SVC_LOG_ERROR("tool_executor_run_async: NULL parameter (exec/meta)");
        return AIRY_ERR_INVALID_PARAM;
    }

    if (out_result) {
        *out_result = NULL;
    }

    tool_result_t *result = NULL;
    int ret = tool_executor_run(exec, meta, params_json, agent_id, &result);

    if (callback && result) {
        callback(result, user_data);
    }

    if (out_result) {
        *out_result = result;
    }

    return ret;
}

uint64_t exec_int_budget_ms(const tool_executor_t *exec)
{
    if (!exec) {
        return 0;
    }
    return gate_int_budget_ms(exec->gate);
}

char *exec_int_pending(tool_executor_t *exec)
{
    if (!exec) {
        return NULL;
    }
    return gate_int_pending(exec->gate);
}

int exec_int_resolve(tool_executor_t *exec, const char *request_id,
                     const char *decision)
{
    if (!exec) {
        return AIRY_ERR_NOT_FOUND;
    }
    return gate_int_resolve(exec->gate, request_id, decision);
}
