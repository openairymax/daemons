/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file executor_run.h
 * @brief Tool-executor synchronous and asynchronous execution.
 */

#ifndef TOOL_EXECUTOR_RUN_H
#define TOOL_EXECUTOR_RUN_H

#include "approval_gate.h"
#include "tool_service_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tool_executor tool_executor_t;

/**
 * @brief Execute a tool.
 * @param exec Executor
 * @param meta Tool metadata
 * @param params_json Parameter JSON
 * @param agent_id Caller Agent ID (NULL/empty = fall back to approval-context default, "tool_d")
 * @param out_result Output result
 * @return 0 on success, other error codes
 */
int tool_executor_run(tool_executor_t *exec, const tool_metadata_t *meta, const char *params_json,
                      const char *agent_id, tool_result_t **out_result);

/* D-9 审计通道：allow_dangerous 透传到审批门，高危工具未审批时拒绝；
 * 结果携带 approval/sandbox 供作业记录留痕。旧签名等价于
 * allow_dangerous=0（默认强制审批语义）。
 * N-9：approval_request_id 非空时交互等待以它作 pending 键（调用方预先
 * 亮出的凭据），缺位由 tool_d 自生成。 */
int tool_executor_run_ex(tool_executor_t *exec, const tool_metadata_t *meta,
                         const char *params_json, const char *agent_id, int allow_dangerous,
                         const char *approval_request_id, tool_result_t **out_result);

/* O-1 可取消执行：cancel_token 非空时，取消会终止正在执行的子进程
 * （外置 execvp 与内置 shell/git/priv 共用同一条捕获链路），结果以
 * AIRY_ERR_CANCELED 上报，不再出现「取消只丢弃结果、进程仍在跑」。 */
struct airy_cancel_token;
int tool_executor_run_cancel(tool_executor_t *exec, const tool_metadata_t *meta,
                             const char *params_json, const char *agent_id, int allow_dangerous,
                             const char *approval_request_id,
                             struct airy_cancel_token *cancel_token, tool_result_t **out_result);

/* N-9 审批干跑：只判会不会走到交互等待（不裁决不阻塞）。返回
 * INTERACTIVE 时 *out_timeout_ms 为等待上限毫秒；DENIED 表示会直接拒绝。 */
approval_gate_verdict_t tool_exec_gate_probe(tool_executor_t *exec, const tool_metadata_t *meta,
                                                 const char *params_json, const char *agent_id,
                                                 int allow_dangerous, uint64_t *out_timeout_ms);

typedef void (*tool_execute_callback_t)(tool_result_t *result, void *user_data);
int tool_executor_run_async(tool_executor_t *exec, const tool_metadata_t *meta,
                            const char *params_json, const char *agent_id,
                            tool_execute_callback_t callback, void *user_data,
                            tool_result_t **out_result);

#ifdef __cplusplus
}
#endif

#endif /* TOOL_EXECUTOR_RUN_H */
