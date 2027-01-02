// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_exec.c
 * @brief agent.run 主流程编排（会话开启 → 分支派发 → 终态装配收尾）。
 *
 * 本文件保留一次 run 的阶段编排入口：会话注册与模型解析、run_start 发帧、
 * 编排/主对话分支选择、取消追溯与结果装配收尾。阶段实现按域拆在同组
 * 翻译单元：依赖 daemon 的会话辅助与 spec 解析在 agent_run_exec_spec.c，
 * 计划与主对话在 agent_run_exec_plan.c，决策链与裁决复核在
 * agent_run_exec_chain.c，契约字段与流式收尾在 agent_run_exec_tail.c；
 * 共享执行上下文与跨域原型收在 agent_run_exec_internal.h。
 * 会话注册表与 spawn+invoke 编排在 agent_run_engine.c，ReAct 工具循环在
 * agent_run_loop.c，流式解复用在 agent_run_stream.c。
 *
 * 所有权约定：cJSON 与字符串在阶段间移动时同步置空源字段，收尾统一由
 * run_free() 释放；result 挂载的节点在挂载后立即移交（源置空）。
 */

#include "agent_run_exec_internal.h"

#include "agent_task_ledger.h"
#include "monitor/agent_trace.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "err_class.h"
#include "error.h"
#include "platform.h"
#include "safe_utf8.h"
#include "svc_logger.h"
#include "svc_model_defaults.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 定义于 agent_turn_ckpt.c；避免为单次调用抬高该内部头的 src 扇入。 */
extern int agent_ckpt_meta(const char *token, const char *sess, char **criteria, char **plan);

void run_free(run_ctx_t *c)
{
    if (c->trace)
        cJSON_Delete(c->trace);
    if (c->think)
        cJSON_Delete(c->think);
    if (c->verify)
        cJSON_Delete(c->verify);
    if (c->spec_owned)
        cJSON_Delete(c->spec_owned);
    AIRY_FREE(c->criteria);
    AIRY_FREE(c->plan);
    AIRY_FREE(c->text);
    AIRY_FREE(c->reason);
    AIRY_FREE(c->resume_out);
    AIRY_MEMSET(c, 0, sizeof(*c));
}

/* C-18 账本侧：终态落 result，过程态落 progress；paused 可续跑，不算终态。
 * 先落账再发帧：流式帧可能因断连丢失，账本不能。
 * D-13（E-20）：取消终态额外记录发起者与时间，replay 才能区分
 * 用户取消与关机取消。 */
static void run_task_log(run_ctx_t *c, const char *state, const char *reason)
{
    const char *key = ledger_key(c->task, c->sess);
    bool cancelled_state = strcmp(state, AGENT_TASK_STATE_CANCELLED) == 0;
    bool terminal = cancelled_state || strcmp(state, AGENT_TASK_STATE_COMPLETED) == 0 ||
                    strcmp(state, AGENT_TASK_STATE_FAILED) == 0 ||
                    strcmp(state, AGENT_TASK_STATE_UNVERIFIED) == 0;
    if (cancelled_state)
        (void)ledger_cancel(key, c->task->plan_id, c->cancel_by, c->cancel_at_ms);
    else if (terminal)
        (void)ledger_result(key, c->task->plan_id, state);
    else
        (void)ledger_progress(key, c->task->plan_id, state, reason);
}

/* task_state 帧载荷（事件信封 data 段）。 */
static cJSON *run_task_state_data(run_ctx_t *c, const char *state, const char *reason,
                                  bool cancelled_state)
{
    cJSON *d = cJSON_CreateObject();
    if (!d)
        return NULL;
    cJSON_AddStringToObject(d, AIRY_RS_K_TASK_ID, c->task->task_id);
    if (c->task->plan_id[0])
        cJSON_AddStringToObject(d, AIRY_RS_K_PLAN_ID, c->task->plan_id);
    cJSON_AddStringToObject(d, AIRY_RS_K_STATE, state);
    if (reason && reason[0])
        cJSON_AddStringToObject(d, AIRY_RS_K_REASON, reason);
    if (cancelled_state) {
        if (c->cancel_by[0])
            cJSON_AddStringToObject(d, AIRY_RS_K_CANCELLED_BY, c->cancel_by);
        if (c->cancel_at_ms)
            cJSON_AddNumberToObject(d, AIRY_RS_K_CANCELLED_AT, (double)c->cancel_at_ms);
    }
    cJSON *tokens = run_tokens_obj(c);
    if (tokens)
        cJSON_AddItemToObject(d, "tokens", tokens);
    return d;
}

/* task_state 帧：C-15 任务时间线的唯一状态出口（仅 task.submit 携带 task
 * 元数据时发帧）。run_id 取 task_id，unregister 之后仍用本地副本。 */
void run_task_state(run_ctx_t *c, const char *state, const char *reason)
{
    if (!c->task || !state || !state[0])
        return;
    bool cancelled_state = strcmp(state, AGENT_TASK_STATE_CANCELLED) == 0;
    run_task_log(c, state, reason);
    if (!c->sink || !c->sink->emit)
        return;
    cJSON *d = run_task_state_data(c, state, reason, cancelled_state);
    if (!d)
        return;
    const char *rid = c->run_id[0] ? c->run_id
                                   : (c->active ? c->active->run_id : c->task->task_id);
    agent_run_emit_event(c->sink, &c->seq, rid, c->sess, AIRY_RS_TYPE_TASK_STATE, d);
}

/* 会话槽位 + 模型解析：调用方给定合法 sess_ ID 时沿用，否则生成新 ID。
 * 模型名属部署策略，机制核不注入厂商默认值——无来源即 fail-closed。 */
static int run_open(run_ctx_t *c)
{
    if (c->session_id && c->session_id[0]) {
        if (!agent_sess_ok(c->session_id)) {
            cJSON *err = cJSON_CreateObject();
            if (err) {
                cJSON_AddNumberToObject(err, AIRY_RS_K_CODE, -32602);
                cJSON_AddStringToObject(err, AIRY_RS_K_MSG, "invalid session_id");
                agent_run_emit_event(c->sink, &c->seq, "", "", AIRY_RS_TYPE_ERROR, err);
            }
            return -1;
        }
        AIRY_STRNCPY_TERM(c->sess, c->session_id, sizeof(c->sess));
    } else if (!(c->resume_token && c->resume_token[0] &&
               ckpt_sess(c->resume_token, c->sess, sizeof(c->sess))))
        agent_run_gen_session_id(c->sess, sizeof(c->sess));
    if (c->resume_token && c->resume_token[0]) {
        char *cr = NULL, *pl = NULL;
        if (agent_ckpt_meta(c->resume_token, c->sess, &cr, &pl)) {
            if (cr && !c->criteria)
                c->criteria = cr;
            else
                AIRY_FREE(cr);
            if (pl && !c->plan)
                c->plan = pl;
            else
                AIRY_FREE(pl);
        }
    }
    c->active = agent_run_register(c->sess);
    if (!c->active)
        return -1;
    /* task 提交以 task_id 作为信封 run_id：同一任务在 CLI/TUI/SDK 与重连
     * 后看到同一条时间线（C-15 N3），不再每次 run 换一个匿名 run_id。 */
    if (c->task && c->task->task_id[0])
        AIRY_STRNCPY_TERM(c->active->run_id, c->task->task_id, sizeof(c->active->run_id));
    else
        agent_run_gen_run_id(c->active->run_id, sizeof(c->active->run_id));
    c->run_start_ms = airy_time_ms();

    if (svc_model_defaults_resolve(c->model, NULL, c->mname, sizeof(c->mname), NULL, 0) == 0)
        return 0;

    SVC_LOG_ERROR("agent.run: no model configured (model.yaml / AIRY_AGENT_MODEL)");
    cJSON *err = cJSON_CreateObject();
    if (err) {
        cJSON_AddNumberToObject(err, AIRY_RS_K_CODE, -32603);
        cJSON_AddNumberToObject(err, AIRY_RS_K_ERROR_CODE, AIRY_ENOENT);
        cJSON_AddStringToObject(err, AIRY_RS_K_MSG,
                                "no model configured: set $AIRY_CONFIG_DIR/model.yaml "
                                "or AIRY_AGENT_MODEL");
        cJSON_AddBoolToObject(err, AIRY_RS_K_RECOVER, 0);
        /* 结构化失败载荷：retryable=false 且 origin=config，客户端据此显示
         * 「去配置模型」而不是「重试」——重试在无模型时永远不会成功。 */
        cJSON *fail = cJSON_CreateObject();
        if (fail) {
            cJSON_AddStringToObject(fail, AIRY_RS_K_ORIGIN, AIRY_RS_ORIGIN_CONFIG);
            cJSON_AddStringToObject(fail, AIRY_RS_K_REASON, AIRY_RS_REASON_CONFIG);
            cJSON_AddNumberToObject(fail, AIRY_RS_K_CODE, AIRY_ENOENT);
            cJSON_AddBoolToObject(fail, AIRY_RS_K_RETRYABLE, 0);
            cJSON_AddStringToObject(fail, AIRY_RS_K_NEXT_ACTION, AIRY_RS_NEXT_INSPECT);
            cJSON_AddItemToObject(err, AIRY_RS_K_FAILURE, fail);
        }
        agent_run_emit_event(c->sink, &c->seq, c->active->run_id, c->sess, AIRY_RS_TYPE_ERROR, err);
    }
    agent_run_unregister(c->active);
    c->active = NULL;
    return -1;
}

/* run_start：决策链写侧 + run_stream 流式推送（同一锚点双写）。 */
static void run_announce(run_ctx_t *c)
{
    char pbuf[520];
    AIRY_STRNCPY_TERM(pbuf, c->prompt, sizeof(pbuf));
    /* 字节级截断可能切在多字节序列中间；回退到字符边界，避免整条 run_start 被 UTF-8 校验丢弃。 */
    pbuf[utf8_prefix_len(pbuf, strlen(pbuf))] = '\0';

    cJSON *evt = cJSON_CreateObject();
    if (evt) {
        cJSON_AddStringToObject(evt, "event", "run_start");
        cJSON_AddStringToObject(evt, "prompt", pbuf);
        ag_ev_rec(ledger_key(c->task, c->sess), "chain", evt);
        cJSON_Delete(evt);
    }

    cJSON *rs = cJSON_CreateObject();
    if (!rs)
        return;
    cJSON_AddStringToObject(rs, AIRY_RS_K_PROMPT, pbuf);
    cJSON_AddStringToObject(rs, AIRY_RS_K_MODEL, c->mname);
    /* task 元数据随 run_start 一次下发：客户端据此渲染任务头（模式与原因
     * 是服务端裁决结果，客户端不自行推断）。 */
    if (c->task) {
        cJSON_AddStringToObject(rs, AIRY_RS_K_TASK_ID, c->task->task_id);
        if (c->task->plan_id[0])
            cJSON_AddStringToObject(rs, AIRY_RS_K_PLAN_ID, c->task->plan_id);
        cJSON_AddStringToObject(rs, AIRY_RS_K_MODE, c->task->mode);
        cJSON_AddStringToObject(rs, AIRY_RS_K_MODE_REASON, c->task->mode_reason);
        cJSON_AddBoolToObject(rs, AIRY_RS_K_GCCP_CONFIRMED, c->task->gccp_confirmed);
        if (c->task->success_criteria && c->task->success_criteria[0])
            cJSON_AddStringToObject(rs, AIRY_RS_K_SUCCESS_CRITERIA,
                                    c->task->success_criteria);
    }
    agent_run_emit_event(c->sink, &c->seq, c->active->run_id, c->sess, AIRY_RS_TYPE_RUN_START, rs);
    run_task_state(c, AGENT_TASK_STATE_SUBMITTED, NULL);
    /* 蓝图是回放的起点：goal 与成功判据在提交时冻结，后续只看事件不改写。 */
    if (c->task)
        (void)ledger_plan(ledger_key(c->task, c->sess),
                                          c->task->plan_id, c->prompt,
                                          c->task->success_criteria);
}

/* 编排分支失败必须上抛为节点失败（rc=SUBAGENT_FAIL），原因走 response
 * 字段 + error 事件同一出口。 */
static void run_orch(run_ctx_t *c)
{
    char *err = NULL;

    c->rc = agent_run_orchestrate(c->agent_spec, c->prompt, &c->text, &err);
    c->trace = cJSON_CreateArray();
    if (c->rc == 0 && c->text) {
        AIRY_FREE(err);
        return;
    }
    AIRY_FREE(c->text);
    c->text = err ? err : AIRY_STRDUP("agent orchestration failed");
    c->rc = AGENT_RUN_RC_SUBAGENT_FAIL;
}

/* D-11：显式给出 agent_file 却解析不了，必须失败而非按默认 spec 继续——
 * 静默降级会让调用方以为指定了角色，实际跑的是别的角色。 */
static int exec_spec(run_ctx_t *c)
{
    if (c->agent_spec || !c->agent_file)
        return 0;
    c->spec_owned = agent_spec_from_file(c->agent_file);
    if (!c->spec_owned)
        return 1;
    c->agent_spec = c->spec_owned;
    return 0;
}

/* 主执行：C-15 统一任务入口一律走思考链（计划-执行-验证），显式角色只作
 * 授权主体；仅非任务直调保留旧编排分支。 */
static void exec_body(run_ctx_t *c)
{
    if (exec_spec(c))
        c->rc = AIRY_ENOENT;
    else if (!c->task && c->agent_spec)
        run_orch(c);
    else
        run_think(c);
}

/* D-13（E-20）：注销前取走取消追溯，终态落账与 task_state 帧共用。 */
static void exec_cancel(run_ctx_t *c)
{
    c->cancelled = agent_run_is_cancelled(c->active);
    if (!c->cancelled)
        return;
    const char *by = NULL;
    run_cancel_meta(c->active, &by, &c->cancel_at_ms);
    if (by && by[0])
        AIRY_STRNCPY_TERM(c->cancel_by, by, sizeof(c->cancel_by));
}

int agent_run_start(const char *prompt, const char *model, const cJSON *history,
                      const char *gccp_answers, const cJSON *agent_spec,
                      const char *agent_file, const char *session_id, int rounds,
                      const char *resume_token, const agent_run_task_meta_t *task,
                      const agent_run_event_sink_t *sink, cJSON **out_result)
{
    *out_result = NULL;
    /* 续跑请求只带令牌不带原 prompt 也合法：历史由令牌摘要重建。 */
    if ((!prompt || !prompt[0]) && (!resume_token || !resume_token[0]))
        return -1;

    run_ctx_t c = {0};
    c.prompt = prompt;
    c.model = model;
    c.history = history;
    c.gccp_answers = gccp_answers;
    c.agent_spec = agent_spec;
    c.agent_file = agent_file;
    c.session_id = session_id;
    c.rounds = rounds;
    c.resume_token = resume_token;
    c.task = task;
    c.sink = sink;
    c.rc = -1;
    /* C-17：请求自带判据先落到 ctx（自持有一份，生命周期与本轮一致）；计划
     * 派生只在缺失时补位。 */
    if (task && task->success_criteria && task->success_criteria[0])
        c.criteria = AIRY_STRDUP(task->success_criteria);

    if (run_open(&c) != 0) {
        AIRY_FREE(c.criteria);
        return -1;
    }

    /* O-51：向 monit_d 开一条 Agent 轨迹（监控不可用时静默跳过）。 */
    {
        cJSON *spec_id = cJSON_IsObject(agent_spec) ? cJSON_GetObjectItem(agent_spec, "id") : NULL;
        if (cJSON_IsString(spec_id) && spec_id->valuestring && spec_id->valuestring[0])
            AIRY_STRNCPY_TERM(c.agent_id, spec_id->valuestring, sizeof(c.agent_id));
        else
            AIRY_STRNCPY_TERM(c.agent_id, "agent_d", sizeof(c.agent_id));
    }
    (void)agent_trace_start(c.agent_id, c.active->run_id, c.trace_id, sizeof(c.trace_id));

    run_announce(&c);
    agent_trace_update(c.trace_id, AGENT_TRACE_STATE_RUNNING, "agent.run");
    exec_body(&c);
    exec_cancel(&c);
    exec_verdict(&c);

    /* 终态必写决策链（0.1.21 L-9）：旧行为只在成功时写 run_result，失败与
     * 取消在链上无终局，看板与回放永远停在 running，只能靠日志猜结果。
     * GCCP 交互轮不是终态，由 run_chain 内部跳过 run_result。 */
    run_chain(&c);
    return exec_finish(&c, out_result);
}
