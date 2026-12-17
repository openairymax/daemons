// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_policy.h
 * @brief Agent run 循环策略域内部契约（模块私有，不对外导出）。
 *
 * 承载 rounds/tokens 解析、失败文案、LLM 参数与工具参数/结果文案等纯策略
 * 原语，以及流式增量推送上下文；仅策略域与 agent_run_loop_internal.h 包含，
 * 目录外不得依赖。
 */

#ifndef AIRY_RT_DAEMON_AGENT_RUN_LOOP_POLICY_H
#define AIRY_RT_DAEMON_AGENT_RUN_LOOP_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cjson/cJSON.h>

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "err_class.h"
#include "platform.h"
#include "safe_utf8.h"
#include "svc_logger.h"
#include "text_utils.h"
#include "agent_run_engine.h"
#include "agent_run_loop.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 增量上屏的栈缓冲上限：常见逐字/逐片增量远小于此值，超限走堆。 */
#define RUN_DELTA_STACK 1024

/* token_delta 推送上下文（流式期间由解帧器逐增量回调）。 */
typedef struct {
    const agent_run_event_sink_t *sink;
    uint64_t *seq;
    const char *run_id;
    const char *sess;
} run_delta_ctx_t;

char *mk_llm_params(const char *model, const cJSON *messages, const cJSON *tools_src, int has_snapshot);
void run_emit_delta(const char *delta, size_t dlen, void *ud);
void stream_res_free(agent_stream_result_t *sr);
char *run_fail_text(int rc);
airy_cancel_token_t *run_tok(const agent_run_session_t *s);
char *run_tool_params(const char *name, const char *args_json, bool allow_dangerous, const char *agent_id, const char *audit_id, const char *approval_request_id);
char *run_tool_text(cJSON *result, int *out_code, int *out_ok);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_AGENT_RUN_LOOP_POLICY_H */
