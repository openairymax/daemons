// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_exec_tail.c
 * @brief agent.run 执行编排域：result 契约字段与流式终态收尾。
 *
 * 装配会话/任务元数据、终态、失败载荷、用量与续跑令牌，追踪段落耗时；
 * 收尾按 message → run_end → error 顺序发帧并注销会话与落轨迹终态。
 */

#include "agent_run_exec_internal.h"

#include "monitor/agent_trace.h"

#include <cjson/cJSON.h>

#include "airy_memory.h"
#include "daemon_metric.h"
#include "airy_run_stream.h"
#include "err_class.h"
#include "error.h"
#include "platform.h"
#include "svc_logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 契约字段：会话/任务元数据、终态、失败载荷、用量与续跑令牌。 */
static void run_fill_meta(run_ctx_t *c, cJSON *result)
{
    cJSON_AddStringToObject(result, "session_id", c->sess);
    /* task 元数据与事件信封同源：客户端用同一 task_id 关联结果与时间线。 */
    if (c->task) {
        cJSON_AddStringToObject(result, AIRY_RS_K_TASK_ID, c->task->task_id);
        if (c->task->plan_id[0])
            cJSON_AddStringToObject(result, AIRY_RS_K_PLAN_ID, c->task->plan_id);
        cJSON_AddStringToObject(result, AIRY_RS_K_MODE, c->task->mode);
        cJSON_AddStringToObject(result, AIRY_RS_K_MODE_REASON, c->task->mode_reason);
        cJSON_AddBoolToObject(result, AIRY_RS_K_GCCP_CONFIRMED, c->task->gccp_confirmed);
        if (c->criteria && c->criteria[0])
            cJSON_AddStringToObject(result, AIRY_RS_K_SUCCESS_CRITERIA, c->criteria);
    }
    /* C-17：复核证据与 result 同源（成功含 ok=true，未过含逐项 actual）。 */
    if (c->verify)
        cJSON_AddItemToObject(result, AIRY_RS_K_VERIFICATION, cJSON_Duplicate(c->verify, 1));
    cJSON_AddStringToObject(result, "response", c->text ? c->text : "");
    /* 一等终态（C-14）：status 是客户端渲染「继续/放弃」的唯一判据，
     * error_code 保留原始码供排障；Paused 时 resume_token 随结果下发，
     * 客户端凭它续跑而不必重发全量历史。 */
    cJSON_AddStringToObject(result, "status",
                            run_state_name(c->rc, c->cancelled, c->fail_code, c->fail_transport));
    if (c->rc != 0) {
        cJSON_AddNumberToObject(result, "error_code", c->rc);
        /* D-10：非取消失败随结果带结构化载荷，CLI/离线调用方无需再解析文案。 */
        if (!c->cancelled) {
            cJSON *fail = run_fail_obj(c);
            if (fail)
                cJSON_AddItemToObject(result, AIRY_RS_K_FAILURE, fail);
        }
    }
    /* O-108：取消终态随结果下发发起者，调用方据此把取消原因写入响应/错误
     * 对象，而不是只能拿到固定文案。 */
    if (c->cancelled && c->cancel_by[0])
        cJSON_AddStringToObject(result, AIRY_RS_K_CANCELLED_BY, c->cancel_by);
    /* O-96：顶层 tokens 对象与 usage 同源（input/output/total）；usage 缺失时
     * 归零并标记 estimated，避免客户端下钻或把缺失当精确值。 */
    cJSON *tokens = cJSON_CreateObject();
    cJSON *usage = run_usage_obj(c);
    if (tokens) {
        const cJSON *pin = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_PROMPT) : NULL;
        const cJSON *pout = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_COMP) : NULL;
        const cJSON *tot = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_TOTAL) : NULL;
        const cJSON *src = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_SRC) : NULL;
        bool estimated = !usage || !cJSON_IsString(src) || !src->valuestring ||
                         strcmp(src->valuestring, AIRY_RS_USAGE_PROVIDER) != 0;
        cJSON_AddNumberToObject(tokens, "input", cJSON_IsNumber(pin) ? pin->valuedouble : 0);
        cJSON_AddNumberToObject(tokens, "output", cJSON_IsNumber(pout) ? pout->valuedouble : 0);
        cJSON_AddNumberToObject(tokens, "total", cJSON_IsNumber(tot) ? tot->valuedouble : 0);
        cJSON_AddBoolToObject(tokens, "estimated", estimated);
        cJSON_AddItemToObject(result, "tokens", tokens);
    }
    if (usage)
        cJSON_AddItemToObject(result, AIRY_RS_K_USAGE, usage);
    cJSON_AddNumberToObject(result, AIRY_RS_K_ROUNDS_USED, c->rounds_used);
    cJSON_AddNumberToObject(result, AIRY_RS_K_ROUNDS_LIMIT, c->rounds_limit);
    cJSON_AddStringToObject(result, AIRY_RS_K_STOP_REASON, run_stop_of(c));
    if (c->resume_out) {
        cJSON_AddStringToObject(result, AIRY_RS_K_RESUME_TOKEN, c->resume_out);
        AIRY_FREE(c->resume_out);
        c->resume_out = NULL;
    }
}

/* 轨迹与思考链：tool_trace 整棵移交；交互轮问题集按成功与否决定是否引导。 */
static void run_fill_trace(run_ctx_t *c, cJSON *result)
{
    /* 思考链不再随 result 直出：仅经 message 帧 reasoning 字段按需（Alt+E）下发。 */
    cJSON_AddItemToObject(result, "tool_trace", c->trace ? c->trace : cJSON_CreateArray());
    c->trace = NULL;
    if (!c->think)
        return;
    /* 交互轮仅在成功时要求继续（失败/熔断轮不得引导用户进入第二段）。 */
    if (c->gccp_round && c->rc == 0) {
        const cJSON *qstr = cJSON_GetObjectItem(c->think, "gccp_questions");
        cJSON_AddBoolToObject(result, "interaction_required", 1);
        /* 客户端（TUI）按 think_d 同名字段判定入问答轮；两键并存兼容
         * 既有调用方，否则交互轮会被当成空正文失败。 */
        cJSON_AddBoolToObject(result, "gccp_need_interaction", 1);
        if (cJSON_IsString(qstr) && qstr->valuestring) {
            cJSON *q = cJSON_Parse(qstr->valuestring);
            if (q)
                cJSON_AddItemToObject(result, "gccp_questions", q);
            else
                cJSON_AddStringToObject(result, "gccp_questions", qstr->valuestring);
        }
    }
    cJSON_AddItemToObject(result, "thinking", c->think);
    c->think = NULL;
}

/* 组装 result：字段契约与旧 gateway 一致（CLI/TUI/SDK 兼容）。 */
static cJSON *run_fill(run_ctx_t *c)
{
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        run_free(c);
        return NULL;
    }
    run_fill_meta(c, result);
    run_fill_trace(c, result);
    if (c->rc == 0 && !c->gccp_round) {
        const char *src = (c->task && c->task->client) ? c->task->client : "";
        agent_persist(c->sess, src, c->prompt, c->text ? c->text : "");
    }
    return result;
}

/* task 终态帧与 run_end.status 同源：paused 表示可凭 resume_token 继续，
 * 客户端不得把 paused 当失败渲染；交互轮已单独发过 paused，不重复。 */
static void run_tail_state(run_ctx_t *c)
{
    if (!c->task || c->gccp_round)
        return;
    const char *ts =
        c->cancelled ? AGENT_TASK_STATE_CANCELLED
                     : run_state_name(c->rc, c->cancelled, c->fail_code, c->fail_transport);
    run_task_state(c, ts, NULL);
}

/* C-17：判据无法取证时终态是 unverified，但正文仍需交付——否则用户拿到
 * 结论却看不到内容，无从判断是否需要补判据。 */
static void run_tail_msg(run_ctx_t *c)
{
    if (c->rc != 0 && c->rc != AGENT_RUN_RC_UNVERIFIED)
        return;
    if (c->gccp_round || !c->text)
        return;
    cJSON *msg = cJSON_CreateObject();
    if (!msg)
        return;
    cJSON_AddStringToObject(msg, AIRY_RS_K_ROLE, "assistant");
    cJSON_AddStringToObject(msg, AIRY_RS_K_CONTENT, c->text);
    /* 思考链随 message 下发但不作为对话内容：客户端仅按需（Alt+E）取用。 */
    if (c->reason && c->reason[0])
        cJSON_AddStringToObject(msg, AIRY_RS_K_REASONING, c->reason);
    agent_run_emit_event(c->sink, &c->seq, c->run_id, c->sess, AIRY_RS_TYPE_MESSAGE, msg);
}

static void run_tail_end(run_ctx_t *c, const cJSON *res, const cJSON *rt, bool resumable)
{
    cJSON *end = cJSON_CreateObject();
    if (!end)
        return;
    cJSON_AddStringToObject(end, AIRY_RS_K_STATUS,
                            run_state_name(c->rc, c->cancelled, c->fail_code, c->fail_transport));
    cJSON_AddNumberToObject(end, AIRY_RS_K_DURATION, (double)(airy_time_ms() - c->run_start_ms));
    cJSON_AddNumberToObject(end, AIRY_RS_K_THINK_MS, (double)c->think_ms);
    dm_metric_add("airy_cognition_latency_ms", (double)c->think_ms, "ms");
    cJSON_AddNumberToObject(end, AIRY_RS_K_LLM_MS, (double)c->llm_ms);
    cJSON_AddNumberToObject(end, AIRY_RS_K_TOOL_MS, (double)c->tool_ms);
    cJSON_AddNumberToObject(end, AIRY_RS_K_USE_TICKS, (double)c->tokens);
    cJSON_AddNumberToObject(end, AIRY_RS_K_ROUNDS_USED, c->rounds_used);
    cJSON_AddNumberToObject(end, AIRY_RS_K_ROUNDS_LIMIT, c->rounds_limit);
    cJSON_AddStringToObject(end, AIRY_RS_K_STOP_REASON, run_stop_of(c));
    if (resumable)
        cJSON_AddStringToObject(end, AIRY_RS_K_RESUME_TOKEN, rt->valuestring);
    /* C-17：复核证据随终态帧下发（成功亦包含 ok=true），客户端据此逐条
     * 呈现判据结果，不再依赖正文字样推断完成。 */
    if (c->verify)
        cJSON_AddItemToObject(end, AIRY_RS_K_VERIFICATION, cJSON_Duplicate(c->verify, 1));
    /* D-10/D-11：终态帧与 result 同源，失败载荷与 usage 一处装配两处下发。 */
    if (c->rc != 0 && !c->cancelled) {
        cJSON *fail = run_fail_obj(c);
        if (fail)
            cJSON_AddItemToObject(end, AIRY_RS_K_FAILURE, fail);
    }
    cJSON *usage = run_usage_obj(c);
    if (usage)
        cJSON_AddItemToObject(end, AIRY_RS_K_USAGE, usage);
    const cJSON *tr = res ? cJSON_GetObjectItem(res, AIRY_RS_K_TOOL_TRACE) : NULL;
    if (cJSON_IsArray(tr) && cJSON_GetArraySize(tr) > 0)
        cJSON_AddItemToObject(end, AIRY_RS_K_TOOL_TRACE, cJSON_Duplicate(tr, 1));
    /* 流式交互轮与同步 result 同源：问题集与引导标记随终态帧下发，
     * 否则客户端只看到 paused 而拿不到问题，交互无法闭环。 */
    if (c->gccp_round && c->rc == 0) {
        cJSON_AddBoolToObject(end, "interaction_required", 1);
        cJSON_AddBoolToObject(end, "gccp_need_interaction", 1);
        const cJSON *q = res ? cJSON_GetObjectItem(res, "gccp_questions") : NULL;
        if (q)
            cJSON_AddItemToObject(end, "gccp_questions", cJSON_Duplicate(q, 1));
    }
    agent_run_emit_event(c->sink, &c->seq, c->run_id, c->sess, AIRY_RS_TYPE_RUN_END, end);
}

static void run_tail_err(run_ctx_t *c, const cJSON *rt, bool resumable)
{
    cJSON *err = cJSON_CreateObject();
    if (!err)
        return;
    cJSON_AddNumberToObject(err, AIRY_RS_K_CODE, -32603);
    cJSON_AddNumberToObject(err, AIRY_RS_K_ERROR_CODE, c->rc);
    /* 明细优先：上游失败只在这里能还原成可操作信息（哪一层、什么码、
     * provider 原话），不回落到整类兜底文案。 */
    cJSON_AddStringToObject(err, AIRY_RS_K_MSG,
                            c->fail_msg[0] ? c->fail_msg
                                           : ((c->text && c->text[0]) ? c->text
                                                                      : run_rc_msg(c->rc)));
    cJSON_AddBoolToObject(err, AIRY_RS_K_RECOVER,
                          resumable || fail_retryable(c->rc, c->fail_code, c->fail_transport));
    cJSON_AddNumberToObject(err, AIRY_RS_K_ROUNDS_USED, c->rounds_used);
    cJSON_AddNumberToObject(err, AIRY_RS_K_ROUNDS_LIMIT, c->rounds_limit);
    cJSON_AddStringToObject(err, AIRY_RS_K_STOP_REASON, run_stop_of(c));
    if (resumable)
        cJSON_AddStringToObject(err, AIRY_RS_K_RESUME_TOKEN, rt->valuestring);
    cJSON *fail = run_fail_obj(c);
    if (fail)
        cJSON_AddItemToObject(err, AIRY_RS_K_FAILURE, fail);
    agent_run_emit_event(c->sink, &c->seq, c->run_id, c->sess, AIRY_RS_TYPE_ERROR, err);
}

/* 流式收尾：message → run_end → error（顺序即客户端可见时序）。
 * res 为已装配的 RPC result：工具轨迹在那里（fill 已接管所有权），
 * 终态帧按需深拷贝一份，流式客户端才能看到参数与结果正文。 */
static void run_tail(run_ctx_t *c, const cJSON *res)
{
    /* D-13：终态落账与流式发帧解耦。同步 task.submit 没有 sink，旧实现
     * 直接返回，决策链只留 run_result，看板与回放永远停在 running，与
     * 流式路径形成两套口径。落账无条件，发帧由 run_task_state 自行判断。 */
    if (!c->sink || !c->sink->emit) {
        run_tail_state(c);
        return;
    }
    /* 续跑令牌已在 run_fill 移交 result，终态帧从那里取同一份文本：
     * run_end 与 error 都必须带，客户端才知道暂停后凭何继续。 */
    const cJSON *rt = res ? cJSON_GetObjectItem(res, AIRY_RS_K_RESUME_TOKEN) : NULL;
    const bool resumable = cJSON_IsString(rt) && rt->valuestring && rt->valuestring[0];

    run_tail_msg(c);
    run_tail_state(c);
    run_tail_end(c, res, rt, resumable);
    if (c->rc != 0 && !c->cancelled)
        run_tail_err(c, rt, resumable);
}

/* 收尾：先落 run_id 副本再注销，装配 result 后发终态帧。 */
int exec_finish(run_ctx_t *c, cJSON **out_result)
{
    /* unregister 会释放 active：run_id 先落地本地副本，下方发帧禁止再触达
     * active。UAF 实锤（2026-09-09 0.1.13 实机回归）：释放后的 run_id 缓冲
     * 被响应文本分配复用，message/run_end 帧 run_id 被污染为内容片段。 */
    AIRY_STRNCPY_TERM(c->run_id, c->active->run_id, sizeof(c->run_id));
    agent_run_unregister(c->active);
    c->active = NULL;
    SVC_LOG_INFO("agent.run done (session=%s, rc=%d, tokens=%llu, cost=%.4f)", c->sess, c->rc,
                 (unsigned long long)c->tokens, c->cost);

    cJSON *result = run_fill(c);
    if (!result)
        return -1;

    run_tail(c, result);
    *out_result = result;
    int ret = c->cancelled ? 1 : c->rc;
    /* O-51：轨迹终态与 run 终态一致（取消优先于 rc）；未开轨迹时为空操作。 */
    agent_trace_end(c->trace_id, c->cancelled ? AGENT_TRACE_STATE_CANCELLED
                                             : (c->rc == 0 ? AGENT_TRACE_STATE_COMPLETED
                                                           : AGENT_TRACE_STATE_FAILED));
    run_free(c);
    return ret;
}
