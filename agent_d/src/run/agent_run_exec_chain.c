// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_exec_chain.c
 * @brief agent.run 执行编排域：决策链事件与裁决复核。
 *
 * 收尾阶段把工具轨迹写入决策链并落 run_result；判据取证（tool_d verifier）
 * 与语义复核（think.review）在此汇合，缺口判定后决定终态。复核拒绝或
 * 取证未过即以 UNMET 确定性失败，chat 轮复核只走 advisory 不降级。
 */

#include "agent_run_exec_internal.h"

#include "agent_review.h"
#include "agent_task_ledger.h"
#include "agent_verify.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "err_class.h"
#include "platform.h"
#include "error.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 终态 issue 留痕（C-18）：取消/降级/未复核/失败/成功五类结论逐轮落账，
 * 看板与回放才能判读字段级原因，而不只看到文本结果。独立成件使 run_chain
 * 的圈复杂度回到基线内（C-19 接线曾把它顶到 16）。 */
static void chain_issue_rec(const char *key, const run_ctx_t *c, bool grad_deg)
{
    if (c->cancelled)
        (void)ledger_issue(key, c->rc, "cancelled");
    else if (grad_deg)
        (void)ledger_issue(key, c->rc, "grad_degraded");
    else if (c->rc == AGENT_RUN_RC_UNVERIFIED)
        (void)ledger_issue(key, c->rc, "unverified");
    else if (c->rc != 0)
        (void)ledger_issue(key, c->rc, c->text);
    else
        (void)ledger_issue(key, 0, "ok"); /* 成功也留 issue 结论，回放三类齐全 */
}

/* 决策链收尾：工具轨迹事件 + run_result（GCCP 交互轮不发 run_result）。 */
void run_chain(run_ctx_t *c)
{
    if (c->trace && cJSON_IsArray(c->trace) && cJSON_GetArraySize(c->trace) > 0)
        run_tools_evt(c);
    if (c->gccp_round)
        return;

    const char *key = ledger_key(c->task, c->sess);
    bool grad_deg = c->task && slots_degraded();
    if (grad_deg && c->rc == 0)
        c->rc = AGENT_RUN_RC_UNVERIFIED;

    cJSON *evt = cJSON_CreateObject();
    if (!evt)
        return;
    cJSON_AddStringToObject(evt, "event", "run_result");
    cJSON_AddNumberToObject(evt, "rc", c->rc);
    cJSON_AddStringToObject(evt, "state", run_state_name(c->rc, c->cancelled));
    /* 决策链与 result/run_end 共用同一个 usage 对象：轨迹回放不必再
     * 按「有的帧有 cost、有的帧只有 token」分别猜键名。 */
    cJSON *usage = run_usage_obj(c);
    if (usage)
        cJSON_AddItemToObject(evt, AIRY_RS_K_USAGE, usage);
    char buf[520];
    AIRY_STRNCPY_TERM(buf, c->text ? c->text : "", sizeof(buf));
    cJSON_AddStringToObject(evt, "text", buf);
    ag_ev_rec(key, "result", evt);
    cJSON_Delete(evt);

    /* 失败与取消必留 issue（C-18）：留痕分支独立成件（见 chain_issue_rec）。 */
    if (c->task)
        chain_issue_rec(key, c, grad_deg);
}

/* C-17：模型自报完成后，由 tool_d verifier 在独立上下文只读复核判据。
 * 关键纪律：[TASK:DONE] 之类的自报不构成完成依据；只有逐项取证通过才是
 * 完成，未过即确定性失败（rc=UNMET），无法取证则记 unverified。 */
static void run_verify(run_ctx_t *c)
{
    cJSON *verification = NULL;
    int vrc = agent_verify_apply(c->criteria, &verification);
    c->verify = verification;
    if (vrc != 0)
        c->rc = vrc;
}

/* R16 / C-4：判据复核通过后再做一次语义复核（t2 语义审查 + t1-f 终裁）。
 * 整链由 think_d 承载（think.review pipeline 档，机制在 coreloopthree）；
 * 每次复核（含 SKIP 与不可达）都落一条 review 事件并带 degraded 标记，
 * 回放能分辨「复核通过」与「没做复核」，不再静默跳过。
 * advisory=true 用于 chat 轮：该轮没有可取证判据，复核不可达只留证不降级，
 * 但终裁拒绝仍按 UNMET 收尾。 */
static void run_review(run_ctx_t *c, bool advisory)
{
    cJSON *art = cJSON_CreateObject();
    if (!art)
        return;
    cJSON_AddStringToObject(art, "text", c->text);
    if (c->verify)
        cJSON_AddItemToObject(art, "verification", cJSON_Duplicate(c->verify, 1));
    char *art_json = cJSON_PrintUnformatted(art);
    cJSON_Delete(art);
    char *facts = c->verify ? cJSON_PrintUnformatted(c->verify) : NULL;
    if (!art_json) {
        AIRY_FREE(facts);
        return;
    }

    agent_review_result_t rv;
    int arc = agent_rev_apply(c->prompt, c->text, art_json, facts, &rv);
    AIRY_FREE(facts);
    AIRY_FREE(art_json);

    const char *key = c->task ? ledger_key(c->task, c->sess) : c->sess;
    cJSON *evt = cJSON_CreateObject();
    if (evt) {
        int degraded = (arc != 0 || rv.verdict == AIRY_REVIEW_SKIP);
        cJSON_AddStringToObject(evt, "event", "review");
        cJSON_AddNumberToObject(evt, "verdict",
                                (double)(arc == 0 ? rv.verdict : AIRY_REVIEW_SKIP));
        cJSON_AddStringToObject(evt, "reason",
                                arc == 0 && rv.reason[0] ? rv.reason : "review unavailable");
        if (degraded)
            cJSON_AddBoolToObject(evt, "degraded", 1);
        ag_ev_rec(key, "review", evt);
        cJSON_Delete(evt);
    }
    /* O-10：复核不可达不得静默跳过并当成功；若此前无其它终态，显式降级为
     * UNVERIFIED，让结果/trace/run_end 如实反映“未能复核”。chat 轮没有
     * 可取证判据，advisory 模式下只留 degraded 证据，不改变 rc。 */
    if (arc != 0 || rv.verdict == AIRY_REVIEW_SKIP) {
        if (!advisory && c->rc == 0) {
            c->rc = AGENT_RUN_RC_UNVERIFIED;
            if (!c->reason)
                c->reason = AIRY_STRDUP(arc != 0 ? "review unavailable" : "review skipped");
        }
        return;
    }
    if (rv.verdict != AIRY_REVIEW_REJECT)
        return;
    AIRY_FREE(c->reason);
    c->reason = rv.reason[0] ? AIRY_STRDUP(rv.reason) : NULL;
    c->rc = AGENT_RUN_RC_UNMET;
}

/* 判据来源二选一：请求自带优先；task 模式缺失时由计划节点 postcondition
 * 汇总派生（用户未给判据的唯一补全路径）。chat 轮不派生判据，但仍在
 * exec_verdict 中走 advisory 语义复核（O-10）。 */
void run_crit_prep(run_ctx_t *c, const cJSON *plan)
{
    if (!c->task || strcmp(c->task->mode, AGENT_TASK_MODE_TASK) != 0)
        return;
    if (c->criteria && c->criteria[0])
        return;
    AIRY_FREE(c->criteria);
    c->criteria = criteria_from_plan(plan);
}

/* D-10：失败载荷唯一装配点。code 原样保留，分层只补语义字段与建议动作。 */
cJSON *run_fail_obj(const run_ctx_t *c)
{
    agent_fail_desc_t d = agent_fail_desc(c->rc, c->fail_denied);
    cJSON *f = cJSON_CreateObject();
    const cJSON *id = c->spec_owned ? cJSON_GetObjectItem(c->spec_owned, "id") : NULL;
    const char *node = c->fail_node[0] ? c->fail_node : "agent_d";

    if (!f)
        return NULL;
    /* 上游失败按实际错误类别再细分：传输层才说「不可达」；可达但瞬时故障
     * （5xx/空响应/解析失败/限流）与配置类（鉴权/模型名/参数/策略拒绝）
     * 都归 provider_error，但只有配置类不可重试——原样重发对瞬时故障有效，
     * 对配置错误只会重复失败。 */
    if (c->rc == AGENT_RUN_RC_LLM_FAIL) {
        airy_err_class_t cls = airy_err_class_of(c->fail_code);
        d.origin = AIRY_RS_ORIGIN_PROVIDER;
        d.reason = c->fail_transport ? AIRY_RS_REASON_PROVIDER : AIRY_RS_REASON_PROVIDER_ERR;
        /* 未携带真实上游码时退回传输判据：无码的 LLM_FAIL 只可能来自
         * llm_d 不可达或协议拒绝，前者可重试、后者不可。 */
        d.retryable = c->fail_code != 0
                          ? (cls != AIRY_ERR_CLASS_CONFIG && cls != AIRY_ERR_CLASS_POLICY)
                          : c->fail_transport;
        d.next_action = d.retryable ? AIRY_RS_NEXT_RETRY : AIRY_RS_NEXT_INSPECT;
    }
    if (!c->fail_node[0] && cJSON_IsString(id) && id->valuestring[0])
        node = id->valuestring;
    cJSON_AddStringToObject(f, AIRY_RS_K_ORIGIN, d.origin);
    cJSON_AddNumberToObject(f, AIRY_RS_K_CODE, c->rc);
    cJSON_AddStringToObject(f, AIRY_RS_K_REASON, d.reason);
    cJSON_AddBoolToObject(f, AIRY_RS_K_RETRYABLE, d.retryable);
    cJSON_AddNumberToObject(f, AIRY_RS_K_BUDGET_USED, c->rounds_used);
    cJSON_AddNumberToObject(f, AIRY_RS_K_BUDGET_TOTAL, c->rounds_limit);
    cJSON_AddStringToObject(f, AIRY_RS_K_NODE, node);
    cJSON_AddStringToObject(f, AIRY_RS_K_NEXT_ACTION, d.next_action);
    /* C-17：逐项证据随失败载荷下发（type/expect/actual/pass），客户端无需
     * 猜测哪条判据未过，也不必回读 verifier。 */
    if (c->verify)
        cJSON_AddItemToObject(f, AIRY_RS_K_VERIFICATION, cJSON_Duplicate(c->verify, 1));
    return f;
}

/* 停止原因（N-7）：工具循环未跑到时（如取值失败）按取消/错误兜底，
 * 保证 result / run_end / error 三处字段恒在，客户端不必判空。 */
const char *run_stop_of(const run_ctx_t *c)
{
    if (c->stop_reason)
        return c->stop_reason;
    return c->cancelled ? AIRY_RS_STOP_CANCELLED : AIRY_RS_REASON_AGENT;
}

/* 终态缺口：空输出 → EMPTY；task 轮无判据 → unverified。
 * 完成判据外部化（C-17）：空输出已判 EMPTY，无需再复核；task 模式一条
 * 判据都拿不到时记 unverified——可交付但不得冒充 completed。 */
static void verdict_gap(run_ctx_t *c)
{
    /* 无输出终态（0.1.21 L-9）：编排成功但终局正文为空，不是「成功但空白」。
     * GCCP 交互轮以问题集为产物、取消轮由取消语义覆盖，二者不判空。 */
    if (c->rc != 0 || c->cancelled || c->gccp_round)
        return;
    if (!c->text || !c->text[0]) {
        c->rc = AGENT_RUN_RC_EMPTY;
        return;
    }
    if (c->task && strcmp(c->task->mode, AGENT_TASK_MODE_TASK) == 0 &&
        (!c->criteria || !c->criteria[0]))
        c->rc = AGENT_RUN_RC_UNVERIFIED;
}

/* 终态判定：缺口先补齐，有判据的 task 轮必须经 verifier 复核，
 * 「模型说完成」不进入终态判定。
 * R16：判据取证通过后再做语义复核（产物 vs 目标），判定作为执行事件落链。 */
void exec_verdict(run_ctx_t *c)
{
    verdict_gap(c);
    if (c->rc != 0 || c->cancelled || c->gccp_round)
        return;
    if (c->criteria && c->criteria[0]) {
        run_verify(c);
        if (c->rc == 0)
            run_review(c, false);
        return;
    }
    /* O-10：chat 轮没有判据可取证，但语义复核仍要覆盖——否则 chat 回答
     * 完全不受复核。不可达只留 degraded 证据（advisory），不把正常对话
     * 判成 UNVERIFIED。 */
    run_review(c, true);
}
