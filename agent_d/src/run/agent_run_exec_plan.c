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

/* 记忆召回：在既有 messages 前追加一条 system 上下文；无命中时原样返回
 * 复制体（工具循环内部仍会再复制一次，此处只负责注入边界）。 */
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
    /* 身份两分账（V-05）：agent_id 是授权主体，取代理档案自报 id；未署名时
     * 使用归一化执行主体 coding_v1（permission_rules.yaml v1.1.0：reactive-agent
     * 归一化到 coding_v1），不再留空依赖 tool_d 回落内部主体。audit_id 才是
     * 留痕主体：命名优先，缺省回退会话 id，tool_d 台账五字段的 agent 位不再
     * 缺位。 */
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
                                  .trace_id = c->trace_id};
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

/* step 帧：计划一经确认即逐条下发（step_status=planned）。客户端据此在
 * 第一个工具调用之前就能渲染步骤清单，而不是等执行完才拿到事后计划。 */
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

/* 计划宣告：决策链事件 + plan 帧。计划帧先于任何工具执行：旧顺序在
 * run_loop 之后才发 plan，客户端只能做事后回显，无法支撑「执行中」的步骤进度。 */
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
        /* 0.1.21 r49：system 必须落在序列首段。旧实现追加在历史之后，
         * 形成 [历史…, system, user] 的中段 system——多数云端端点会忽略，
         * 严格的本地模板（llama.cpp --jinja / vLLM）直接 400，且模型会把
         * 计划当作用户最后一轮的一部分，表现为「答非所问」。 */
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

/* 双思考 DAG 计划：先宣告计划与步骤再执行（C-15 顺序修复）；计划注入
 * system 首部，并以轮次边界约束防止模型延续历史主题作答。 */
static void run_plan(run_ctx_t *c, const cJSON *plan)
{
    char *plan_str = cJSON_PrintUnformatted(plan);
    if (!plan_str)
        return;

    /* C-17：计划到手即确定生效判据（请求自带或节点 postcondition 派生），
     * 使执行阶段与收尾阶段看到同一份判据。 */
    run_crit_prep(c, plan);
    run_plan_out(c, plan, plan_str);
    run_plan_steps(c, plan);
    run_task_state(c, AGENT_TASK_STATE_PLANNED, NULL);
    run_plan_msgs(c, plan_str);
    AIRY_FREE(plan_str);
}

/* 计划不可用：task 模式必须显式告知「规划失败」并降级直跑，而不是伪装成
 * 一次本来就不需要计划的任务。客户端据此区分两种情形并决定是否重试规划。 */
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
    /* C-14：续跑令牌已携带步骤摘要与待续目标，必须直接进入工具循环；
     * 再走 think/GCCP/GRAD 会重放整轮规划并覆盖令牌种子，使续跑 token
     * 与首次全量持平。 */
    if (c->resume_token && c->resume_token[0] &&
        ckpt_tok_active(c->resume_token, c->sess) == 1) {
        run_plan_none(c, "resume_token");
        run_loop(c, c->history);
        return;
    }
    /* chat 轮是纯对话文本生成：不得进入 think_d 的 GCCP/GRAD 规划门禁。
     * 客户端 GCCP 提问与 GRAD 流程图生成显式声明 mode=chat，若同会话残留
     * 未确认的 GCCP 状态，服务端探测器会回 gccp_need_interaction，本轮正文
     * 为空，GRAD 永远为空并在确认后重复生成。 */
    if (c->task && strcmp(c->task->mode, AGENT_TASK_MODE_CHAT) == 0) {
        run_loop(c, c->history);
        return;
    }
    t0 = airy_time_ms();
    /* L-8（0.1.21）：task 模式能走到这里必然已过 GCCP 门禁（confirmed
     * 为真），把确认状态贯通给 think_d，执行轮不再被交互挂起截停。 */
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
    /* 预算耗尽已是终态（trace/正文完整移交），不得当作「计划段未执行」
     * 再降级重跑一遍——那会把已消耗的轮次与产物整体作废。task 模式下
     * 计划段失败也不重放：第二次 run_loop 会掩盖首次失败的真实原因。 */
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

/* D-11：usage 结构化。provider 实报优先；无实报按字符数估算并标注来源，
 * 避免客户端把缺失计量误读成零消耗。形状的唯一实现在 agent_run_ledger.c，
 * 此处只做字段搬运，result/run_end/run_result 三处共用同一键名。 */
cJSON *run_usage_obj(const run_ctx_t *c)
{
    agent_usage_in_t in = {
        c->tokens,
        c->tokens_in,
        c->tokens_out,
        c->prompt ? strlen(c->prompt) : 0,
        c->text ? strlen(c->text) : 0,
        c->cost,
    };
    return agent_usage_obj(&in);
}

cJSON *run_tokens_obj(const run_ctx_t *c)
{
    if (!c)
        return NULL;
    cJSON *usage = run_usage_obj(c);
    const cJSON *pin = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_PROMPT) : NULL;
    const cJSON *pout = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_COMP) : NULL;
    const cJSON *tot = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_TOTAL) : NULL;
    const cJSON *src = usage ? cJSON_GetObjectItem(usage, AIRY_RS_K_USAGE_SRC) : NULL;
    bool estimated = !usage || !cJSON_IsString(src) || !src->valuestring ||
                     strcmp(src->valuestring, AIRY_RS_USAGE_PROVIDER) != 0;
    cJSON *tokens = cJSON_CreateObject();
    if (!tokens) {
        if (usage)
            cJSON_Delete(usage);
        return NULL;
    }
    cJSON_AddNumberToObject(tokens, "input", cJSON_IsNumber(pin) ? pin->valuedouble : 0);
    cJSON_AddNumberToObject(tokens, "output", cJSON_IsNumber(pout) ? pout->valuedouble : 0);
    cJSON_AddNumberToObject(tokens, "total", cJSON_IsNumber(tot) ? tot->valuedouble : 0);
    cJSON_AddBoolToObject(tokens, "estimated", estimated);
    if (usage)
        cJSON_Delete(usage);
    return tokens;
}
