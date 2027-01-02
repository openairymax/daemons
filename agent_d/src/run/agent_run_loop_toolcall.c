// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_toolcall.c
 * @brief Agent run 循环单次工具调用域：审批装填、换路、执行/记账/落盘。
 *
 * 将单次工具调用的解析、拒绝、执行、记账、落盘拆为可分阶段验证的函数，
 * 并把等价换路与检查点键派生收在同一域，降低核心循环分支复杂度。
 */

#include "agent_run_loop_internal.h"
#include "monitor/agent_trace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* N-9：执行路径的审批事件面装填。run_alt_try 与 run_tc_exec 共用同一
 * 装配，帧序号沿用父链（子 run 借 seq_ext），凭据即出现在同一事件流。 */
static run_appr_ui_t run_appr_ui(const loop_ctx_t *r)
{
    run_appr_ui_t ui = {r->args->sink, run_seqp(r), r->run_id, r->sess};
    return ui;
}


int run_alt_try(loop_ctx_t *r, run_alt_t *alt, run_exec_fn exec, char **out, cJSON **fbev)
{
    char fit[160];
    run_fit(fit, sizeof(fit), alt->args);
    cJSON *ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL, alt->tool);
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL_ID, "");
        cJSON_AddStringToObject(ev, AIRY_RS_K_ARGS, fit);
    }
    run_ev_send(r, AIRY_RS_TYPE_TOOL_START, ev);

    char *res = NULL;
    int code = 0;
    uint64_t t0 = airy_time_ms();
    run_appr_ui_t ui = run_appr_ui(r);
    int rc = exec(alt->tool, alt->args, &res, &code, r->args->allow_dangerous,
                  run_tok(r->args->session), r->args->agent_id, r->args->audit_id, &ui);
    r->out->tool_ms += airy_time_ms() - t0;
    if (rc != 0 && code != 0)
        run_cat_revoke(r, alt->tool, code);

    run_fit(fit, sizeof(fit), res ? res : "");
    ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL, alt->tool);
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL_ID, "");
        cJSON_AddStringToObject(ev, AIRY_RS_K_STATUS, rc == 0 ? "ok" : "error");
        cJSON_AddStringToObject(ev, AIRY_RS_K_RESULT_HASH, fit);
    }
    run_ev_send(r, AIRY_RS_TYPE_TOOL_END, ev);

    if (fbev) {
        cJSON *fb = cJSON_CreateObject();
        if (fb) {
            cJSON_AddStringToObject(fb, "tool", alt->tool);
            cJSON_AddStringToObject(fb, "note", alt->note);
            cJSON_AddNumberToObject(fb, "ok", rc == 0 ? 1 : 0);
            *fbev = fb;
        }
    }
    if (rc == 0) {
        AIRY_FREE(*out);
        *out = res;
        return 0;
    }
    /* 换路也失败：回填两段原因并明确「表内已无替代」，让模型下一步只能
     * 换参数或询问用户——这是可解释终止，不是静默重试。 */
    char both[768];
    snprintf(both, sizeof(both),
             "Error: %s failed and its equivalent %s also failed (%s). No further equivalent tool "
             "is available: change the arguments or ask the user.",
             *out ? *out : "", alt->tool, res ? res : "");
    AIRY_FREE(*out);
    AIRY_FREE(res);
    *out = AIRY_STRDUP(both);
    return -1;
}


/* 解析本次调用并广播 tool_start，随后算出调用签名与重复闸门。 */
void run_tc_head(loop_ctx_t *r, run_tc_t *c, cJSON *tc)
{
    cJSON *fn = cJSON_GetObjectItem(tc, "function");
    cJSON *fname = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
    cJSON *fargs = fn ? cJSON_GetObjectItem(fn, "arguments") : NULL;
    cJSON *tcid = cJSON_GetObjectItem(tc, "id");
    char buf[160];

    c->tname = cJSON_IsString(fname) ? fname->valuestring : "";
    c->targs = cJSON_IsString(fargs) ? fargs->valuestring : "{}";
    c->tid = cJSON_IsString(tcid) ? tcid->valuestring : "";
    run_fit(buf, sizeof(buf), c->targs);
    cJSON *ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL, c->tname);
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL_ID, c->tid);
        cJSON_AddStringToObject(ev, AIRY_RS_K_ARGS, buf);
    }
    run_ev_send(r, AIRY_RS_TYPE_TOOL_START, ev);
    c->sig = run_call_sig(c->tname, c->targs);
    c->blocked = repeat_blocked(r->fail_sig, r->fail_repeat, c->sig);
}

/* C-16：派发面与下发面同源。模型可能凭历史记忆调用本轮目录外的工具
 * （已撤销或不存在的），这里不执行并回填可行动原因。 */
void run_tc_miss(loop_ctx_t *r, run_tc_t *c)
{
    const char *why = cat_block(r->cat_denied, c->tname);

    c->erc = -1;
    snprintf(c->note, sizeof(c->note),
             "Error: tool \"%s\" is not available in this run's catalog (reason: %s); "
             "choose a tool from the current tool list or ask the user.",
             c->tname, why ? why : "not_listed");
    c->res = AIRY_STRDUP(c->note);
    snprintf(c->note, sizeof(c->note), "tool %s not in catalog; dispatch refused", c->tname);
    c->why = c->note;
}

/* 同一调用已连败两次：不再执行，换路要求直接作为工具结果回传，模型下一轮
 * 必须换参数、换工具或询问用户，而不是原样重试。 */
void run_tc_block(loop_ctx_t *r, run_tc_t *c)
{
    c->erc = -1;
    snprintf(c->note, sizeof(c->note),
             "Error: identical call to %s rejected after %d consecutive failures with the "
             "same arguments; change the arguments, switch tools, or ask the user before "
             "retrying.",
             c->tname, r->fail_repeat);
    c->res = AIRY_STRDUP(c->note);
    snprintf(c->note, sizeof(c->note),
             "identical call %s blocked after %d failures; strategy switch required", c->tname,
             r->fail_repeat);
    c->why = c->note;
}

/* R11：在途取消。结果已无意义，以 canceled 收尾本轮，由外层按取消终止整次 run。 */
void run_tc_cancel(loop_ctx_t *r, run_tc_t *c)
{
    cJSON *ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL_ID, c->tid);
        cJSON_AddStringToObject(ev, AIRY_RS_K_STATUS, "canceled");
        cJSON_AddStringToObject(ev, AIRY_RS_K_RESULT_HASH, "");
    }
    run_ev_send(r, AIRY_RS_TYPE_TOOL_END, ev);
}

/* 委派工具的本地派发（N-8）：不经 tool_d，直接跑一次子 run，再把结论按
 * 普通工具结果的形状回填。用量并入父账本；取消按在途取消收口本轮。 */
static int run_tc_sub(loop_ctx_t *r, run_tc_t *c)
{
    agent_sub_req_t q = {0};
    agent_sub_out_t o;
    uint64_t t0 = airy_time_ms();
    int rc;

    q.args = c->targs;
    q.model = r->args->model;
    q.session = r->args->session;
    q.sink = r->args->sink;
    q.seq = run_seqp(r);
    q.run_id = r->run_id;
    q.sess_id = r->sess;
    q.agent_id = r->args->agent_id;
    q.audit_id = r->args->audit_id;
    q.token_cap = tokens_resolve(r->args->token_budget);
    q.allow_dangerous = r->args->allow_dangerous;

    rc = sub_task_run(&q, &o);
    r->out->tool_ms += airy_time_ms() - t0;
    r->out->tokens += o.tokens;
    r->out->tokens_in += o.tokens_in;
    r->out->tokens_out += o.tokens_out;
    r->out->llm_ms += o.llm_ms;
    r->out->tool_ms += o.tool_ms;
    r->out->cost += o.cost;

    if (rc == AIRY_ECANCELLED) {
        r->user_cancel = 1;
        run_tc_cancel(r, c);
        AIRY_FREE(o.text);
        return 1;
    }
    c->res = o.text;
    c->erc = rc == 0 ? 0 : -1;
    return 0;
}

/* D-10：审批/策略拒绝单独留痕，失败归因可区分「工具坏了」与「人没批」。 */
static void run_tc_revoke(loop_ctx_t *r, run_tc_t *c, int code)
{
    if (c->erc == 0 || code == 0)
        return;
    if (code == AIRY_ERR_PERMISSION_DENIED || code == AIRY_EPERM || code == AIRY_EACCES)
        r->denied = 1;
    run_cat_revoke(r, c->tname, code);
}

/* C-25：失败且不属策略拒绝时，按等价表换路一次；开关关闭则保持旧语义
 * （只计数）。无替代时把原因写进 why，复盘可见。 */
static void run_tc_fallback(loop_ctx_t *r, run_tc_t *c, int code)
{
    if (run_alt_deny(code) || !run_alt_enabled())
        return;
    run_alt_t alt;
    if (run_alt_plan(c->tname, c->targs, &alt) && run_cat_has(r->catalog, alt.tool)) {
        c->erc = run_alt_try(r, &alt, run_tool_exec, &c->res, &c->fbev);
        snprintf(c->note, sizeof(c->note), "%s failed; switched to %s", c->tname, alt.tool);
        c->why = c->note;
    } else {
        snprintf(c->note, sizeof(c->note),
                 "no equivalent tool for %s; arguments must change or the user must be asked",
                 c->tname);
        c->why = c->note;
    }
    run_alt_free(&alt);
}

/* 真实执行 + 目录撤销 + C-25 等价换路；返回 1 表示已按取消终止（结果不入账）。 */
static int run_tc_exec(loop_ctx_t *r, run_tc_t *c)
{
    int code = 0;
    uint64_t t0 = airy_time_ms();

    /* 每个工具调用记一个 EXECUTING_TOOL 采样点（location=工具名），
     * 使观测轨迹能还原工具链而非只有一帧 agent.run。 */
    if (r->args->trace_id && r->args->trace_id[0])
        agent_trace_update(r->args->trace_id, AGENT_TRACE_STATE_EXECUTING_TOOL, c->tname);
    if (sub_is_tool(c->tname))
        return run_tc_sub(r, c);
    run_appr_ui_t ui = run_appr_ui(r);
    c->erc = run_tool_exec(c->tname, c->targs, &c->res, &code, r->args->allow_dangerous,
                              run_tok(r->args->session), r->args->agent_id, r->args->audit_id,
                              &ui);
    r->out->tool_ms += airy_time_ms() - t0;
    if (r->args->session && agent_run_is_cancelled(r->args->session)) {
        r->user_cancel = 1;
        run_tc_cancel(r, c);
        AIRY_FREE(c->res);
        c->res = NULL;
        return 1;
    }
    run_tc_revoke(r, c, code);
    if (c->erc == 0)
        return 0;
    run_tc_fallback(r, c, code);
    return 0;
}

/* C-1 连败计数：失败仍完整入账/推送后再判断熔断出口。被闸门拒绝的调用
 * 尚未真正执行，不计入熔断，避免替模型把 run 直接判死。 */
void run_tc_acct(loop_ctx_t *r, run_tc_t *c)
{
    if (!c->blocked && fail_streak_inc(&r->streak, c->erc)) {
        r->fused = 1;
        snprintf(r->fuse, sizeof(r->fuse), "%s: %s", c->tname, c->res ? c->res : "");
        r->fuse[utf8_prefix_len(r->fuse, strlen(r->fuse))] = '\0';
    }
    if (!c->blocked)
        run_repeat_bump(&r->fail_sig, &r->fail_repeat, c->sig, c->erc);
    if (!c->why && c->erc != 0 && r->fail_repeat == AGENT_RUN_TOOL_SWITCH_REPEAT) {
        /* 第二次相同失败：本步即标注原因，复盘能看出下一步为何被拒。 */
        snprintf(c->note, sizeof(c->note),
                 "identical call %s failed %d times in a row; next identical call will be rejected",
                 c->tname, r->fail_repeat);
        c->why = c->note;
    }
}

/* tool_end 事件：result_hash 取结果前 160 字节（UTF-8 安全截断）。 */
static void tc_rec_event(loop_ctx_t *r, run_tc_t *c)
{
    char buf[160];
    AIRY_STRNCPY_TERM(buf, c->res ? c->res : "", sizeof(buf));
    buf[utf8_prefix_len(buf, strlen(buf))] = '\0';
    cJSON *ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL_ID, c->tid);
        cJSON_AddStringToObject(ev, AIRY_RS_K_STATUS, c->erc == 0 ? "ok" : "error");
        cJSON_AddStringToObject(ev, AIRY_RS_K_RESULT_HASH, buf);
    }
    run_ev_send(r, AIRY_RS_TYPE_TOOL_END, ev);
}

/* 检查点键唯一取用点：显式键（子 run 隔离）> run_id > 会话号。 */
const char *run_ckpt_key(const loop_ctx_t *r)
{
    if (r->ckpt_key && r->ckpt_key[0])
        return r->ckpt_key;
    return r->run_id ? r->run_id : r->sess;
}

/* D-12：工具边界即检查点。令牌只含边界前的步骤摘要，守护重启后客户端
 * 凭 agent.turns 取回令牌续跑，不会重复执行已完成的工具。 */
static void tc_rec_cp(loop_ctx_t *r, const char *tname)
{
    if (r->out->rounds_used > 0) {
        char *tok = run_resume_emit(r);
        if (tok) {
            const char *key = run_ckpt_key(r);
            if (key && key[0])
                agent_ckpt_save(key, r->sess, r->out->rounds_used, r->out->rounds_limit,
                                cJSON_GetArraySize(r->trace), tname, tok,
                                r->args->criteria, r->args->plan);
            AIRY_FREE(tok);
        }
    }
}

/* 回填 messages / 台账 / trace（后者供最终响应），并在工具边界落检查点。
 * 回填预算（C-23）：长输出按 8 KB 头尾保留，超出部分以标记替代，避免整段
 * 塞回上下文挤掉后续轮次；预算与 UTF-8 边界由 string SSoT 统一裁决。 */
void run_tc_rec(loop_ctx_t *r, run_tc_t *c)
{
    tc_rec_event(r, c);

    char *content = airy_text_budget(c->res ? c->res : "Tool execution failed", 0);
    if (!content)
        content = AIRY_STRDUP("Tool execution failed");

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "tool");
    cJSON_AddStringToObject(msg, "tool_call_id", c->tid);
    cJSON_AddStringToObject(msg, "content", content ? content : "Tool execution failed");
    cJSON_AddItemToArray(r->messages, msg);
    agent_ledger_add(&r->lg, "tool_result", content, 0, msg);

    cJSON *tr = cJSON_CreateObject();
    cJSON_AddStringToObject(tr, "tool", c->tname);
    cJSON_AddStringToObject(tr, "arguments", c->targs);
    cJSON_AddStringToObject(tr, "result", content ? content : "");
    cJSON_AddNumberToObject(tr, "ok", c->erc == 0 ? 1 : 0);
    if (c->why)
        cJSON_AddStringToObject(tr, "switch_reason", c->why);
    if (c->fbev)
        cJSON_AddItemToObject(tr, "fallback", c->fbev);
    cJSON_AddItemToArray(r->trace, tr);

    tc_rec_cp(r, c->tname);
    AIRY_FREE(content);
    AIRY_FREE(c->res);
    c->res = NULL;
}

/* 单条工具调用：tool_start → 执行 → 连败计数 → tool_end → 回填 messages /
 * 台账 / trace（后者供最终响应）。返回熔断是否触发。 */
int run_tool_one(loop_ctx_t *r, cJSON *tc)
{
    run_tc_t c = {0};

    run_tc_head(r, &c, tc);
    if (!run_cat_has(r->catalog, c.tname))
        run_tc_miss(r, &c);
    else if (c.blocked)
        run_tc_block(r, &c);
    else if (run_tc_exec(r, &c))
        return r->fused;
    run_tc_acct(r, &c);
    run_tc_rec(r, &c);
    return r->fused;
}
