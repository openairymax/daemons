/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/* @file builtin.h */


#ifndef AIRY_RT_TOOL_BUILTIN_H
#define AIRY_RT_TOOL_BUILTIN_H

#include "tool_service_types.h"

#ifdef __cplusplus
extern "C" {
#endif


int tool_builtin_is_builtin(const char *executable);

/* C-16：工具 id 是否在内置分派表中。供目录可用性判定区分
 * missing_handler（登记了 builtin: 标记却没有实现）与可执行工具。 */
int tool_builtin_exists(const char *tool_id);

/* Execute a built-in tool: tool_id in {fs_read, fs_write, fs_list,
 * shell_run, web_fetch, ...}. params_json is the OpenAI tool_call
 * arguments (JSON object string); the result is written to res
 * (output/error/exit_code/success). timeout_ms is the execution budget
 * from the tool metadata (0 = executor default). */
int tool_builtin_run(const char *tool_id, const char *params_json, uint32_t timeout_ms,
                     tool_result_t *res);

/* O-1：内置工具取消令牌（线程局部，由 executor 在调用内置实现前设置）。
 * shell/git/priv 的捕获循环按此令牌终止子进程；取值为 NULL 表示不可取消。 */
struct airy_cancel_token;
void tool_builtin_set_cancel_token(struct airy_cancel_token *tok);
struct airy_cancel_token *tool_builtin_cancel_token(void);

/* 内置执行被取消时的退出码（与 airy_process_run_capture 的 -3 对齐）。 */
#define BUILTIN_RC_CANCELED (-3)

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_BUILTIN_H */
