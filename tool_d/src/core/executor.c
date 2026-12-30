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
#include "core/executor_internal.h"
#include "core/executor_run.h"
#include "core/executor_gate.h"
#include "sandbox/os_sandbox.h"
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
                                 .cancel_token = cancel_token,
                                 .native_sandbox = NULL,
                                 .working_dir = NULL};
    /* 三端统一装配原生隔离：Linux 走 Landlock/seccomp，macOS 走 seatbelt，
     * Windows 走作业对象（由 platform 进程层附加）。WORKSPACE 模式下缺少
     * 隔离原语不再静默降级，直接 fail-closed。 */
    os_sandbox_cfg_t         sb_cfg;
    airy_native_sandbox_t    native_sb;
    const char              *rw_paths[4] = {NULL, NULL, NULL, NULL};
    os_sandbox_cfg_from_env(&sb_cfg);
    airy_native_sandbox_init(&native_sb);
    if (sb_cfg.mode != OS_SANDBOX_MODE_OFF && sb_cfg.workspace[0] != '\0') {
        rw_paths[0] = sb_cfg.workspace;
#ifndef _WIN32
        /* 外部工具普遍依赖临时目录与 /dev/null，按最小集合显式放行。 */
        rw_paths[1] = "/tmp";
        rw_paths[2] = "/dev/null";
#endif
        native_sb.enabled = 1;
        native_sb.deny_network = sb_cfg.net_access ? 0 : 1;
        native_sb.global_read = (sb_cfg.mode == OS_SANDBOX_MODE_STRICT) ? 0 : 1;
        native_sb.allow_no_landlock = 0;
        native_sb.rw_paths = rw_paths;
        targs.native_sandbox = &native_sb;
        targs.working_dir = sb_cfg.workspace;
    }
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
        tool_bt_cancel_set(cancel_token);
        int brc = tool_builtin_exec(exec, meta, params_json, result, start_time);
        tool_bt_cancel_set(NULL);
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
int tool_exec_cancel(tool_executor_t *exec, const tool_metadata_t *meta,
                             const char *params_json, const char *agent_id, int allow_dangerous,
                             const char *approval_request_id, airy_cancel_token_t *cancel_token,
                             tool_result_t **out_result)
{
    return executor_run_impl(exec, meta, params_json, agent_id, allow_dangerous,
                             approval_request_id, cancel_token, out_result);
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
