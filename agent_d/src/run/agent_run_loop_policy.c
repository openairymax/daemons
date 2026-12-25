// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_policy.c
 * @brief Agent run 循环策略域：轮次/token 解析、失败文案与参数/结果装配。
 *
 * 无状态原语集中于此，避免核心循环与执行面各自复制预算换算、文案映射与
 * JSON 参数拼装逻辑；流式增量推送上下文与栈缓冲契约见 policy 头。
 */

#include "agent_run_loop_policy.h"
#include "airy_tool_schema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 纯策略原语 ---- */

/* 轮次上限解析（N-7）：请求值优先；未给则读策略面环境变量；都没有即 0
 * （不设上限，运行到完成）。机制层不再设数字硬界——止损交给同参重复失败、
 * token 预算与取消三个安全阀，轮次数字本身不是「失控」的判据。 */
int rounds_resolve(int requested)
{
    if (requested > 0)
        return requested;
    const char *env = getenv("AIRY_AGENT_TOOL_ROUNDS");
    if (env && *env) {
        int n = atoi(env);
        if (n >= 0)
            return n;
    }
    return AGENT_RUN_ROUNDS_AUTO;
}

/* token 预算解析（N-7）：请求值优先；策略面覆盖（显式 0 = 不限）；否则机制
 * 缺省。非法值按缺省处理——把解析失败当成「不限」会放走失控运行。 */
uint64_t tokens_resolve(uint64_t requested)
{
    if (requested > 0)
        return requested;
    const char *env = getenv(AGENT_RUN_TOKENS_ENV);
    if (env && *env) {
        char *end = NULL;
        unsigned long long v = strtoull(env, &end, 10);
        if (end && *end == '\0')
            return (uint64_t)v;
    }
    return AGENT_RUN_TOKENS_DEFAULT;
}

/* D-10：按原始退出码分类失败。只描述语义，不改码；retryable 表示原样重发
 * 是否安全，next_action 给出客户端下一步（重试/续跑/人工介入）。
 *
 * 重试策略（客户端一律读载荷字段，不得按文案自行推断）：
 *   成因             origin    reason            retryable  next_action
 *   预算耗尽         agent     budget            1          resume
 *   工具熔断         tool      tool              0          inspect
 *   审批拒绝         tool      denied            0          inspect
 *   上游不可达       provider  provider          1          retry
 *   上游瞬时故障     provider  provider_error    1          retry
 *   上游配置错误     provider  provider_error    0          inspect
 * 「瞬时」指 5xx/空响应/解析失败/限流等原样重发安全的上游故障；「配置」
 * 指鉴权/模型名/参数/策略拒绝，重发只会重复失败。两者都归 provider_error，
 * 区别只在 retryable——该字段由 'E' 帧真实上游码的错误类别判定。
 * retryable 只表示「原样重发是否安全」，不等于能推进：budget 必须用令牌
 * 续跑，重发同一 prompt 只会再耗一轮预算；denied 需人工放行后重提。 */
agent_fail_desc_t fail_classify(int rc, int denied, int fail_code, int fail_transport)
{
    agent_fail_desc_t d = {AIRY_RS_ORIGIN_AGENT, AIRY_RS_REASON_AGENT, 0,
                           AIRY_RS_NEXT_INSPECT};
    if (denied && rc == AGENT_RUN_RC_TOOL_FUSE) {
        /* 熔断由拒绝引起时归因为审批，而非「工具坏了」。 */
        d.origin = AIRY_RS_ORIGIN_TOOL;
        d.reason = AIRY_RS_REASON_DENIED;
        return d;
    }
    switch (rc) {
    case AIRY_EBUDGET:
        d.reason = AIRY_RS_REASON_BUDGET;
        d.retryable = 1;
        d.next_action = AIRY_RS_NEXT_RESUME;
        break;
    case AGENT_RUN_RC_TOOL_FUSE:
        d.origin = AIRY_RS_ORIGIN_TOOL;
        d.reason = AIRY_RS_REASON_TOOL;
        break;
    case AGENT_RUN_RC_EMPTY:
        d.reason = AIRY_RS_REASON_EMPTY;
        d.retryable = 1;
        d.next_action = AIRY_RS_NEXT_RETRY;
        break;
    case AGENT_RUN_RC_UNMET:
        /* 判据未过是确定性事实：证据已随 verification 下发，重发同一请求
         * 不会改变结果，必须按逐项 expect/actual 修复产物。 */
        d.origin = AIRY_RS_ORIGIN_VERIFIER;
        d.reason = AIRY_RS_REASON_UNMET;
        d.next_action = AIRY_RS_NEXT_ADJUST;
        break;
    case AGENT_RUN_RC_UNVERIFIED:
        d.origin = AIRY_RS_ORIGIN_VERIFIER;
        d.reason = AIRY_RS_REASON_UNVERIFIED;
        d.retryable = 1;
        break;
    case -1:
        d.origin = AIRY_RS_ORIGIN_PROVIDER;
        d.reason = AIRY_RS_REASON_PROVIDER;
        d.retryable = 1;
        d.next_action = AIRY_RS_NEXT_RETRY;
        break;
    case AGENT_RUN_RC_LLM_FAIL: {
        /* 上游失败：配置错（鉴权/模型名）重试无用，但传输与 5xx 可重试。
         * 明细在 fail_msg，客户端据此选择「修复配置」或「重试」。 */
        airy_err_class_t cls = airy_err_class_of(fail_code);
        d.origin = AIRY_RS_ORIGIN_PROVIDER;
        d.reason = fail_transport ? AIRY_RS_REASON_PROVIDER : AIRY_RS_REASON_PROVIDER_ERR;
        d.retryable = fail_code != 0
                          ? (cls != AIRY_ERR_CLASS_CONFIG && cls != AIRY_ERR_CLASS_POLICY)
                          : fail_transport;
        d.next_action = d.retryable ? AIRY_RS_NEXT_RETRY : AIRY_RS_NEXT_INSPECT;
        break;
    }
    default:
        break;
    }
    return d;
}

int fail_retryable(int rc, int fail_code, int fail_transport)
{
    if (rc != AGENT_RUN_RC_LLM_FAIL)
        return 0;
    return fail_classify(rc, 0, fail_code, fail_transport).retryable;
}

const char *run_state_name(int rc, int cancelled, int fail_code, int fail_transport)
{
    if (cancelled)
        return "failed";
    if (rc == AGENT_RUN_RC_UNMET || rc == AGENT_RUN_RC_TOOL_FUSE)
        return "failed";
    if (rc == AGENT_RUN_RC_LLM_FAIL && !fail_retryable(rc, fail_code, fail_transport))
        return "failed";
    if (rc == AGENT_RUN_RC_UNVERIFIED)
        return AIRY_RS_STATE_UNVERIFIED;
    if (rc == 0)
        return "completed";
    return "paused";
}

/* 构建 llm_d complete_stream 请求（透传本轮工具目录与常规生成参数）。
 * 不在此处写 max_tokens：输出上限的权威在配置面（model.yaml max_output），
 * 由 llm_d 的生成参数解析统一裁决；调用方写死一个数值会让该配置永久失效。
 * temperature/top_p 同理归模型条目，客户端不复制默认值。
 * tools_src 是 catalog_load 产出的本轮目录快照（OpenAI tools 条目）。
 * has_snapshot 区分「快照为空」与「从未取到快照」：前者如实下发无工具，
 * 后者才回落静态 SSoT bootstrap（事件标 catalog_source=static）。 */
char *mk_llm_params(const char *model, const cJSON *messages, const cJSON *tools_src,
                                  int has_snapshot)
{
    cJSON *params = cJSON_CreateObject();
    if (!params)
        return NULL;
    cJSON_AddStringToObject(params, "model", model);
    cJSON_AddItemToObject(params, "messages", cJSON_Duplicate(messages, 1));
    cJSON *tools = has_snapshot ? cJSON_Duplicate(tools_src, 1)
                                : cJSON_Parse(AIRY_TOOLS_JSON_SOURCE);
    /* 空目录不带 tools 键：部分 provider 拒收空数组，且「没有可用工具」
     * 与「没给工具定义」在模型侧等价。 */
    if (tools && cJSON_GetArraySize(tools) > 0)
        cJSON_AddItemToObject(params, "tools", tools);
    else
        cJSON_Delete(tools);
    char *params_str = cJSON_PrintUnformatted(params);
    cJSON_Delete(params);
    return params_str;
}



/* 真实增量即时上屏：载荷按解帧器给出的长度全量承载（不截断、不分片丢内容）；
 * 空增量不产生事件，保证帧数与解帧器回调次数一一对应。
 * dlen 是权威长度：不依赖缓冲区在 dlen 处已置 NUL（长度超过栈缓冲时走堆）。 */
void run_emit_delta(const char *delta, size_t dlen, void *ud)
{
    run_delta_ctx_t *c = (run_delta_ctx_t *)ud;
    if (!c || !c->sink || !c->sink->emit || !delta || dlen == 0)
        return;

    char stackbuf[RUN_DELTA_STACK];
    char *buf = dlen < sizeof(stackbuf) ? stackbuf : (char *)AIRY_MALLOC(dlen + 1);
    if (!buf)
        return;
    AIRY_MEMCPY(buf, delta, dlen);
    buf[dlen] = '\0';

    cJSON *td = cJSON_CreateObject();
    if (td) {
        cJSON_AddStringToObject(td, AIRY_RS_K_DELTA, buf);
        agent_run_emit_event(c->sink, c->seq, c->run_id, c->sess, AIRY_RS_TYPE_TOKEN_DELTA, td);
    }
    if (buf != stackbuf)
        AIRY_FREE(buf);
}

/* L2 呈现层按 class 分诊（0.1.19 §3.7.2 N1）：只有 transport 才允许说
 * "服务不可达"；business/policy/config/internal 必须透传原始错误码与
 * 文案，避免把工具业务失败误导为守护进程离线。 */
char *run_fail_text(int rc)
{
    char buf[512];
    const char *s;
    if (rc == AIRY_ERR_CANCELED)
        return AIRY_STRDUP("Error: tool call canceled by user");
    if (rc == 0)
        rc = AIRY_ERR_PROTOCOL;
    s = airy_err_str(rc);
    if (!s || !s[0])
        s = "unknown error";
    if (airy_err_class_of(rc) == AIRY_ERR_CLASS_TRANSPORT)
        snprintf(buf, sizeof(buf), "Error: tool service unreachable (%s, code: %d)", s, rc);
    else
        snprintf(buf, sizeof(buf), "Error: %s (code: %d)", s, rc);
    return AIRY_STRDUP(buf);
}

/* 会话取消令牌的唯一取用点。令牌只被等待循环读取，对 const 会话取地址不
 * 破坏不可变约定；没有会话（纯执行路径）时退化为阻塞调用。 */
airy_cancel_token_t *run_tok(const agent_run_session_t *s)
{
    return s ? (airy_cancel_token_t *)&s->cancel : NULL;
}

/* 组装 execute_tool 参数；分配失败返回 NULL。身份两分账（V-05/N-9）：
 * agent_id 是授权主体，由调用方解析为命名代理或归一化执行主体 coding_v1；
 * audit_id 是审计主体（命名为准，缺省为会话实例号），只进台账不参与 ACL。
 * 凭据 approval_request_id 非空才下发：交互审批的 pending 键由 agent_d 预先
 * 亮出，tool_d 以同一凭据开 pending（N-9），裁决回帧据此对上本次执行。 */
char *run_tool_params(const char *name, const char *args_json, bool allow_dangerous,
                             const char *agent_id, const char *audit_id,
                             const char *approval_request_id)
{
    cJSON *params = cJSON_CreateObject();
    if (!params)
        return NULL;
    cJSON_AddStringToObject(params, "tool_id", name);
    cJSON_AddBoolToObject(params, "allow_dangerous", allow_dangerous);
    if (agent_id && agent_id[0])
        cJSON_AddStringToObject(params, "agent_id", agent_id);
    if (audit_id && audit_id[0])
        cJSON_AddStringToObject(params, "audit_id", audit_id);
    if (approval_request_id && approval_request_id[0])
        cJSON_AddStringToObject(params, "approval_request_id", approval_request_id);
    cJSON *pargs = cJSON_Parse(args_json && args_json[0] ? args_json : "{}");
    if (!pargs)
        pargs = cJSON_CreateObject();
    cJSON_AddItemToObject(params, "params", pargs);
    char *str = cJSON_PrintUnformatted(params);
    cJSON_Delete(params);
    return str;
}

/* 结果分诊：成败以 err_code 为准（缺失才回落 success 布尔），且「成功但产出为空」
 * 不再记成功——空正文记成功会让回执与事实脱节；业务错误透传原始 error 与码。 */
char *run_tool_text(cJSON *result, int *out_code, int *out_ok)
{
    cJSON *err_code = cJSON_GetObjectItem(result, "err_code");
    cJSON *success = cJSON_GetObjectItem(result, "success");
    cJSON *output = cJSON_GetObjectItem(result, "output");
    cJSON *error = cJSON_GetObjectItem(result, "error");
    cJSON *ecode = cJSON_GetObjectItem(result, "error_code");
    int reported_ok = cJSON_IsNumber(err_code)
                          ? err_code->valueint == 0
                          : (cJSON_IsNumber(success) && success->valueint != 0);
    int has_output = cJSON_IsString(output) && output->valuestring && output->valuestring[0];

    *out_ok = reported_ok && has_output;
    if (reported_ok && !has_output)
        return AIRY_STRDUP("Error: tool reported success with empty output");
    if (*out_ok)
        return AIRY_STRDUP(output->valuestring);
    const char *e =
        cJSON_IsString(error) && error->valuestring ? error->valuestring : "execution failed";
    int code = cJSON_IsNumber(ecode) ? ecode->valueint : 0;
    char diag[768];
    airy_err_t ec = AIRY_ERR_UNKNOWN;
    if (airy_err_json_get(result, NULL, &ec, diag, sizeof(diag), NULL) == 0 && diag[0]) {
        e = diag;
        code = (int)ec;
    }
    char buf[1024];
    *out_code = code;
    if (code != 0)
        snprintf(buf, sizeof(buf), "Error: %s (code: %d)", e, code);
    else
        snprintf(buf, sizeof(buf), "Error: %s", e);
    return AIRY_STRDUP(buf);
}
