// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_exec_plan.c
 * @brief agent.run 执行编排域：计划（GCCP plan）与主对话阶段。
 *
 * 负责记忆召回注入、ReAct 工具循环调用、计划步骤解析与 plan 帧、
 * 判据派生触发、主对话/降级路径选择、工具轨迹事件与用量对象装配。
 */

#include "agent_run_exec_internal.h"

#include "agent_task_ledger.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "err_class.h"
#include "error.h"
#include "platform.h"
#include "safe_utf8.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- run 阶段编排 ---- */

/* 记忆召回：在 messages 前注入 system 上下文；无命中时返回原样复制体。 */
static cJSON *run_msgs_mem(run_ctx_t *c, const cJSON *history)
{
    cJSON *msgs = (history && cJSON_IsArray(history)) ? cJSON_Duplicate(history, 1)
                                                      : cJSON_CreateArray();
    char *mem = msgs ? run_mem_recall(c->sess, c->prompt) : NULL;

    if (!mem)
        return msgs;
    cJSON *sys = cJSON_CreateObject();
    if (sys) {
        cJSON_AddStringToObject(sys, "role", "system");
        cJSON_AddStringToObject(sys, "content", mem);
        cJSON_InsertItemInArray(msgs, 0, sys);
    }
    AIRY_FREE(mem);
    return msgs;
}

/* 工具循环：产物所有权移交给上下文。 */
static void run_loop(run_ctx_t *c, const cJSON *history)
{
    cJSON *msgs = run_msgs_mem(c, history);
    /* 身份两分账（V-05）：agent_id 取档案自报 id，缺省归一化 coding_v1；
     * audit_id 为留痕主体，命名优先、缺省回退会话 id。 */
    cJSON *spec_id = cJSON_IsObject(c->agent_spec) ? cJSON_GetObjectItem(c->agent_spec, "id")
                                                   : NULL;
    const char *named = (cJSON_IsString(spec_id) && spec_id->valuestring[0])
                            ? spec_id->valuestring
                            : NULL;
    const char *subject = named ? named : "coding_v1";
    const char *audit_id = named ? named : c->sess;
    agent_run_loop_args_t args = {.prompt = c->prompt,
                                  .history = msgs,
                                  .model = c->mname,
                                  .session = c->active,
                                  .sink = c->sink,
                                  .rounds = c->rounds,
                                  .token_budget = c->task ? (uint64_t)c->task->budget_tokens : 0,
                                  .seconds_budget = c->task ? c->task->budget_seconds : 0,
                                  .resume_token = c->resume_token,
                                  .allow_dangerous = c->task && c->task->allow_dangerous,
                                  .agent_id = subject,
                                  .audit_id = audit_id,
                                  .trace_id = c->trace_id,
                                  .criteria = c->criteria,
                                  .plan = c->plan};
    agent_run_loop_result_t lr = {0};

    c->rc = agent_run_tool_loop(&args, &lr);
    cJSON_Delete(msgs);
    c->llm_ms += lr.llm_ms;
    c->tool_ms += lr.tool_ms;
    c->trace = lr.trace;
    c->text = lr.text;
    c->reason = lr.reason;
    c->resume_out = lr.resume_token;
    c->rounds_used = lr.rounds_used;
    c->rounds_limit = lr.rounds_limit;
    c->stop_reason = lr.stop_reason;
    c->tokens = lr.tokens;
    c->cost = lr.cost;
    c->tokens_in = lr.tokens_in;
    c->tokens_out = lr.tokens_out;
    AIRY_STRNCPY_TERM(c->fail_node, lr.fail_node, sizeof(c->fail_node));
    c->fail_denied = lr.fail_denied;
    AIRY_STRNCPY_TERM(c->fail_msg, lr.fail_msg, sizeof(c->fail_msg));
    c->fail_transport = lr.fail_transport;
    c->fail_code = lr.fail_code;
}

/* 计划单步的可读文本：元素可能是字符串，或含 title/step/goal/action 的对象。 */
static const char *plan_step_text(const cJSON *step)
{
    if (cJSON_IsString(step))
        return step->valuestring;
    if (cJSON_IsObject(step)) {
        static const char *const keys[] = {"title", "step", "goal", "action", NULL};
        for (size_t i = 0; keys[i]; i++) {
            const cJSON *v = cJSON_GetObjectItem(step, keys[i]);
            if (cJSON_IsString(v) && v->valuestring && v->valuestring[0])
                return v->valuestring;
        }
    }
    return NULL;
}

/* step 帧：计划确认即逐条下发 planned，客户端可在首个工具调用前渲染步骤。 */
static void run_plan_steps(run_ctx_t *c, const cJSON *plan)
{
    const cJSON *steps = atk_plan_steps(plan);
    if (!steps)
        return;
    int n = cJSON_GetArraySize(steps);
    for (int i = 0; i < n; i++) {
        cJSON *d = cJSON_CreateObject();
        if (!d)
            return;
        if (c->task) {
            cJSON_AddStringToObject(d, AIRY_RS_K_TASK_ID, c->task->task_id);
            if (c->task->plan_id[0])
                cJSON_AddStringToObject(d, AIRY_RS_K_PLAN_ID, c->task->plan_id);
        }
        cJSON_AddNumberToObject(d, AIRY_RS_K_STEP_INDEX, i);
        cJSON_AddNumberToObject(d, AIRY_RS_K_STEP_COUNT, n);
        cJSON_AddStringToObject(d, AIRY_RS_K_STEP_STATUS, "planned");
        const char *txt = plan_step_text(cJSON_GetArrayItem(steps, i));
        if (txt)
            cJSON_AddStringToObject(d, AIRY_RS_K_STEP, txt);
        agent_run_emit_event(c->sink, &c->seq, c->active->run_id, c->sess, AIRY_RS_TYPE_STEP, d);
    }
}

/* 计划宣告：决策链事件 + plan 帧，且先于任何工具执行以支撑执行中进度。 */
static void run_plan_out(run_ctx_t *c, const cJSON *plan, const char *plan_str)
{
    cJSON *evt = cJSON_CreateObject();
    if (evt) {
        cJSON_AddStringToObject(evt, "event", "plan");
        cJSON_AddStringToObject(evt, "plan", plan_str);
        ag_ev_rec(ledger_key(c->task, c->sess), "chain", evt);
        cJSON_Delete(evt);
    }

    cJSON *ps = cJSON_CreateObject();
    if (!ps)
        return;
    cJSON_AddStringToObject(ps, AIRY_RS_K_PLAN, plan_str);
    if (c->task) {
        cJSON_AddStringToObject(ps, AIRY_RS_K_TASK_ID, c->task->task_id);
        if (c->task->plan_id[0])
            cJSON_AddStringToObject(ps, AIRY_RS_K_PLAN_ID, c->task->plan_id);
    }
    const cJSON *steps = atk_plan_steps(plan);
    if (steps)
        cJSON_AddNumberToObject(ps, AIRY_RS_K_STEP_COUNT, cJSON_GetArraySize(steps));
    agent_run_emit_event(c->sink, &c->seq, c->active->run_id, c->sess, AIRY_RS_TYPE_PLAN, ps);
}

/* 计划注入：system 首部承接 DAG，user 收原文 prompt，历史仅供指代消解。 */
static void run_plan_msgs(run_ctx_t *c, const char *plan_str)
{
    cJSON *messages = (c->history && cJSON_IsArray(c->history) &&
                       cJSON_GetArraySize((cJSON *)c->history) > 0)
                          ? cJSON_Duplicate(c->history, 1)
                          : cJSON_CreateArray();
    if (!messages)
        return;
    cJSON *sys = cJSON_CreateObject();
    if (sys) {
        static const char k_pre[] =
            "You are executing a task under the AgentRT "
            "dual-thinking system (GCCP goal confirmation + "
            "GRAD plan critique). A verified action plan has "
            "been produced. Follow this DAG plan strictly:\n";
        static const char k_post[] =
            "\n【执行纪律】必须调用可用工具实际完成计划步骤，不得"
            "只复述计划、只描述打算或只给文字步骤。首步需要写"
            "文件或执行命令时，本轮立即发出对应工具调用；工具"
            "返回后再判断是否完成，全部完成才给简短最终答复。\n"
            "【轮次边界】历史消息（若有）仅供指代消解；回答必须"
            "直接针对本任务的最后一条用户消息，禁止延续历史"
            "主题作答。";
        size_t need = sizeof(k_pre) + strlen(plan_str) + sizeof(k_post);
        char *content = (char *)AIRY_MALLOC(need);
        if (content) {
            snprintf(content, need, "%s%s%s", k_pre, plan_str, k_post);
            cJSON_AddStringToObject(sys, "content", content);
            AIRY_FREE(content);
        } else {
            cJSON_AddStringToObject(sys, "content", k_pre);
        }
        cJSON_AddStringToObject(sys, "role", "system");
        /* 0.1.21 r49：system 必须位于序列首段，中段 system 会被忽略或 400。 */
        cJSON_InsertItemInArray(messages, 0, sys);
    }
    cJSON *usr = cJSON_CreateObject();
    if (usr) {
        cJSON_AddStringToObject(usr, "role", "user");
        cJSON_AddStringToObject(usr, "content", c->prompt);
        cJSON_AddItemToArray(messages, usr);
    }
    run_task_state(c, AGENT_TASK_STATE_EXECUTING, NULL);
    run_loop(c, messages);
    cJSON_Delete(messages);
}

/* 双思考 DAG 计划：先宣告再执行（C-15），system 首部注入并约束轮次边界。 */
static void run_plan(run_ctx_t *c, const cJSON *plan)
{
    char *plan_str = cJSON_PrintUnformatted(plan);
    if (!plan_str)
        return;

    /* C-17：计划到手即固定生效判据（请求自带或节点 postcondition 派生）。 */
    run_crit_prep(c, plan);
    AIRY_FREE(c->plan);
    c->plan = AIRY_STRDUP(plan_str);
    run_plan_out(c, plan, plan_str);
    run_plan_steps(c, plan);
    run_task_state(c, AGENT_TASK_STATE_PLANNED, NULL);
    run_plan_msgs(c, plan_str);
    AIRY_FREE(plan_str);
}

/* 计划不可用：task 模式显式告知规划失败后降级直跑，供客户端决定是否重试。 */
static void run_plan_none(run_ctx_t *c, const char *reason)
{
    if (!c->task)
        return;
    cJSON *d = cJSON_CreateObject();
    if (d) {
        cJSON_AddStringToObject(d, AIRY_RS_K_TASK_ID, c->task->task_id);
        if (c->task->plan_id[0])
            cJSON_AddStringToObject(d, AIRY_RS_K_PLAN_ID, c->task->plan_id);
        cJSON_AddStringToObject(d, AIRY_RS_K_REASON, reason ? reason : "plan_unavailable");
        agent_run_emit_event(c->sink, &c->seq, c->active->run_id, c->sess,
                             AIRY_RS_TYPE_PLAN_UNAVAILABLE, d);
    }
    run_task_state(c, AGENT_TASK_STATE_EXECUTING, reason);
}

/* 主对话：think_d 不可达或无 plan 一律降级为直接 LLM 工具循环（既有语义）。 */
void run_think(run_ctx_t *c)
{
    uint64_t t0;
    /* C-14：续跑令牌已带步骤摘要与待续目标，直接进入工具循环避免重放覆盖。 */
    if (c->resume_token && c->resume_token[0] &&
        ckpt_tok_active(c->resume_token, c->sess) == 1) {
        if (c->plan && c->plan[0]) {
            cJSON *plan = cJSON_Parse(c->plan);
            if (plan) {
                run_plan_out(c, plan, c->plan);
                run_plan_steps(c, plan);
                cJSON_Delete(plan);
                run_plan_msgs(c, c->plan);
                return;
            }
        }
        run_plan_none(c, "resume_token");
        run_loop(c, c->history);
        return;
    }
    /* chat 轮不进入 think_d 的 GCCP/GRAD 门禁，避免残留状态导致正文为空。 */
    if (c->task && strcmp(c->task->mode, AGENT_TASK_MODE_CHAT) == 0) {
        run_loop(c, c->history);
        return;
    }
    t0 = airy_time_ms();
    /* L-8（0.1.21）：task 模式已过 GCCP 门禁，贯通 confirmed 避免交互挂起。 */
    int think_rc = agent_think(c->sess, c->prompt, c->gccp_answers,
                               c->task && c->task->gccp_confirmed, &c->think);
    c->think_ms += airy_time_ms() - t0;
    if (think_rc != 0 || !c->think) {
        run_plan_none(c, "think_unavailable");
        run_loop(c, c->history);
        return;
    }

    if (cJSON_IsTrue(cJSON_GetObjectItem(c->think, "gccp_need_interaction"))) {
        c->gccp_round = 1;
        c->trace = cJSON_CreateArray();
        c->rc = 0;
        /* 交互轮没有执行：task 停在 paused，等客户端补齐 goal 后再提交。 */
        run_task_state(c, AGENT_TASK_STATE_PAUSED, "gccp_interaction_required");
        SVC_LOG_INFO("agent.run: GCCP interaction round (session=%s)", c->sess);
        return;
    }
    const cJSON *plan = cJSON_GetObjectItem(c->think, "plan");
    if (plan) {
        run_plan(c, plan);
    } else {
        run_plan_none(c, "plan_missing");
        run_loop(c, c->history);
        return;
    }
    /* 预算耗尽为终态；计划段失败不重放，避免作废产物或掩盖真实原因。 */
    if (c->rc < 0 && c->rc != AIRY_EBUDGET && !c->task)
        run_loop(c, c->history);
}

/* 决策链 tools 事件：工具轨迹按帧裁剪（单字段 160 字节，最多 32 条）。 */
void run_tools_evt(run_ctx_t *c)
{
    cJSON *evt = cJSON_CreateObject();
    if (!evt)
        return;
    cJSON_AddStringToObject(evt, "event", "tools");

    cJSON *arr = cJSON_CreateArray();
    int n = cJSON_GetArraySize(c->trace);
    for (int i = 0; arr && i < n && i < 32; i++) {
        const cJSON *t = cJSON_GetArrayItem(c->trace, i);
        const cJSON *tool = cJSON_GetObjectItem(t, "tool");
        const cJSON *args = cJSON_GetObjectItem(t, "arguments");
        const cJSON *res = cJSON_GetObjectItem(t, "result");
        cJSON *item = cJSON_CreateObject();
        if (!item)
            continue;
        char buf[160];
        cJSON_AddStringToObject(item, "tool", cJSON_IsString(tool) ? tool->valuestring : "");
        AIRY_STRNCPY_TERM(buf, cJSON_IsString(args) ? args->valuestring : "", sizeof(buf));
        buf[utf8_prefix_len(buf, strlen(buf))] = '\0';
        cJSON_AddStringToObject(item, "args", buf);
        AIRY_STRNCPY_TERM(buf, cJSON_IsString(res) ? res->valuestring : "", sizeof(buf));
        buf[utf8_prefix_len(buf, strlen(buf))] = '\0';
        cJSON_AddStringToObject(item, "result", buf);
        cJSON_AddItemToArray(arr, item);
    }
    if (arr)
        cJSON_AddItemToObject(evt, "tools", arr);
    ag_ev_rec(ledger_key(c->task, c->sess), "chain", evt);
    cJSON_Delete(evt);
}

/* usage 形状唯一实现在 agent_run_ledger.c，此处只做字段装配。 */
static void ctx_usage_in(const run_ctx_t *c, agent_usage_in_t *in)
{
    *in = (agent_usage_in_t){
        c->tokens,
        c->tokens_in,
        c->tokens_out,
        c->prompt ? strlen(c->prompt) : 0,
        c->text ? strlen(c->text) : 0,
        c->cost,
    };
}

cJSON *run_usage_obj(const run_ctx_t *c)
{
    if (!c)
        return NULL;
    agent_usage_in_t in;
    ctx_usage_in(c, &in);
    return agent_usage_obj(&in);
}

cJSON *run_tokens_obj(const run_ctx_t *c)
{
    if (!c)
        return NULL;
    agent_usage_in_t in;
    ctx_usage_in(c, &in);
    return agent_tok_obj(&in);
}
