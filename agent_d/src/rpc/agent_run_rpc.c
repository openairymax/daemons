// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_rpc.c
 * @brief agent.run / agent.cancel RPC 适配层（M1-1a 引擎下沉）。
 *
 * agent.run 由 gateway 迁入 agent_d 的进程内引擎后，外部调用方
 * （CLI/SDK/经 gateway 转发）以 JSON-RPC `agent.run` / `agent.cancel`
 * 访问。本文件把请求参数解析为引擎入参，并把引擎结果组装为与旧
 * gateway 一致的 JSON-RPC 响应（session_id/response/usage/tool_trace/
 * thinking 契约不变），保证 CLI/TUI/SDK 零改动迁移。usage 是唯一的
 * 计量载荷（prompt/completion/total/cost/source），不再下发平铺键。
 */

#include "run/agent_run_engine.h"
#include "run/agent_task_ledger.h"
#include "agent_run_args.h"
#include "agent_d_internal.h"
#include "svc_agent_d.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "daemon_platform_ext.h"
#include "daemon_rpc_client.h"
#include "error.h"
#include "jsonrpc_helpers.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <string.h>

/* ---- run_stream 流式事件推送（M1-1d 协议先行） ---- */

/* sink->emit 回调：把事件信封序列化为单行 JSON 帧推送 socket（\n 收尾，
 * 与 llm_d complete_stream 的流式 framing 一致；EOF 由连接关闭表示）。 */
typedef struct {
    airy_sock_t fd;
    int failed;
} rs_sink_ctx_t;

static void rs_sink_emit(const char *type, cJSON *env, void *ud)
{
    rs_sink_ctx_t *ctx = (rs_sink_ctx_t *)ud;
    (void)type;
    if (!ctx || ctx->failed || !env)
        return;
    char *json = cJSON_PrintUnformatted(env);
    if (!json)
        return;
    size_t jl = strlen(json);
    char *frame = (char *)AIRY_MALLOC(jl + 2);
    if (!frame) {
        AIRY_FREE(json);
        return;
    }
    AIRY_MEMCPY(frame, json, jl);
    frame[jl] = '\n';
    frame[jl + 1] = '\0';
    AIRY_FREE(json);
    if (airy_sock_send(ctx->fd, frame, jl + 1) < 0)
        ctx->failed = 1;
    AIRY_FREE(frame);
}

static void task_submit_common(cJSON *params, int id, airy_sock_t fd,
                               const agent_run_event_sink_t *sink);

/* agent.run_stream 请求处理：与 task.submit_stream 走同一门禁主流程。
 * 旧入口不得绕过模式裁决/GCCP 门禁/判据门禁直入引擎。 */
static void handle_run_stream(cJSON *params, int id, airy_sock_t client_fd)
{
    rs_sink_ctx_t sink_ctx = {client_fd, 0};
    agent_run_event_sink_t sink = {rs_sink_emit, &sink_ctx};
    task_submit_common(params, id, client_fd, &sink);
    /* 流式帧已逐条推送；连接关闭即 EOF，客户端 daemon_rpc_call_stream 据此收尾。 */
}

DAEMON_RPC_SHELL(run_stream, handle_run_stream)

/* D-10：失败面唯一出口。把引擎 result 的 failure 载荷挂到 error.data，
 * 客户端无需解析文案即可知道原因与下一步；无载荷时才退回 err_detail。
 * 协议层保持 error（以 result 返回会让调用方按成功路径继续）。 */
static void run_send_fail(airy_sock_t fd, int id, const char *detail, const cJSON *failure)
{
    const char *msg = (detail && detail[0]) ? detail : "agent.run failed";
    cJSON *data = failure ? cJSON_Duplicate((cJSON *)failure, 1) : cJSON_CreateObject();
    cJSON *rid = cJSON_CreateNumber(id);
    char *resp = NULL;

    if (data && !failure && detail && detail[0])
        cJSON_AddStringToObject(data, AIRY_RS_K_DETAIL, detail);
    if (rid)
        resp = jsonrpc_create_error_response(rid, JSONRPC_INTERNAL_ERROR, msg, data);
    cJSON_Delete(rid);
    if (!resp) {
        /* 构包失败时 data 已随 error_response 释放，统一走无 data 兜底。 */
        JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, msg, id);
        return;
    }
    (void)jsonrpc_route_response(fd, resp, strlen(resp));
    AIRY_FREE(resp);
}

/* O-108：取消分支必须把原因写进错误对象，不得只回固定文案。
 * 原因取引擎 result 的 stop_reason，发起者取 cancelled_by（若引擎提供）。 */
static void run_send_cancel(airy_sock_t fd, int id, const cJSON *result)
{
    const char *reason = AIRY_RS_STOP_CANCELLED;
    cJSON *data = cJSON_CreateObject();
    const cJSON *sr = result ? cJSON_GetObjectItem(result, AIRY_RS_K_STOP_REASON) : NULL;
    const cJSON *by = result ? cJSON_GetObjectItem(result, AIRY_RS_K_CANCELLED_BY) : NULL;

    if (cJSON_IsString(sr) && sr->valuestring && sr->valuestring[0])
        reason = sr->valuestring;
    if (data) {
        cJSON_AddStringToObject(data, AIRY_RS_K_REASON, reason);
        if (cJSON_IsString(by) && by->valuestring && by->valuestring[0])
            cJSON_AddStringToObject(data, AIRY_RS_K_CANCELLED_BY, by->valuestring);
    }
    run_send_fail(fd, id, "Request cancelled by user", data);
    if (data)
        cJSON_Delete(data);
}

static void task_finish_sync(airy_sock_t fd, int id, int rc, cJSON *result);

/* agent.run 请求处理：旧直连接口保留兼容，但必须与 task.submit 走同一
 * 门禁主流程（模式裁决 / GCCP / 判据），不得绕过直接起引擎。 */
static void handle_run(cJSON *params, int id, airy_sock_t client_fd)
{
    task_submit_common(params, id, client_fd, NULL);
}

/* ---- task.submit / task.submit_stream：统一任务编排入口（C-15） ---- */

/* needs_intent / needs_criteria 等「零执行」结果的唯一下发口：同步请求走
 * JSON-RPC 成功帧，流式请求作为 task_state 帧下发（state 与 status 同名），
 * 客户端按 state 渲染补全表单。obj 的所有权移交本函数。 */
static void task_send_notice(int id, airy_sock_t fd, const agent_run_event_sink_t *sink,
                             const char *task_id, cJSON *obj)
{
    if (!obj) {
        if (!sink)
            JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR,
                               "task.submit failed: notice build", id);
        return;
    }
    if (!sink) {
        JSONRPC_SEND_SUCCESS(fd, obj, id);
        return;
    }
    const char *st = json_str(obj, AIRY_RS_K_STATUS);
    if (st)
        cJSON_AddStringToObject(obj, AIRY_RS_K_STATE, st);
    uint64_t seq = 0;
    agent_run_emit_event(sink, &seq, task_id ? task_id : "", "", AIRY_RS_TYPE_TASK_STATE, obj);
}

/* 流式裁决失败：必须回一帧错误事件；静默 EOF 会被客户端误判为服务重启。 */
static void task_emit_fail(const agent_run_event_sink_t *sink, const char *msg)
{
    cJSON *err = cJSON_CreateObject();
    if (!err)
        return;
    cJSON_AddStringToObject(err, AIRY_RS_K_MSG, msg);
    uint64_t seq = 0;
    agent_run_emit_event(sink, &seq, "", "", AIRY_RS_TYPE_ERROR, err);
}

/* 裁决执行模式；失败时释放自持串并按需回错。 */
static int task_decide_mode(task_args_t *a, agent_run_task_meta_t *meta, int id, airy_sock_t fd,
                            const agent_run_event_sink_t *sink)
{
    /* 续跑请求可以只带令牌（原始诉求在检查点里），此时没有 goal 可跑规则；
     * 暂停的回合属于任务执行链，按 task 模式恢复。 */
    const char *declared = a->declared_mode;
    if ((!declared || !declared[0]) && (!a->goal || !a->goal[0]) &&
        a->resume_token && a->resume_token[0] &&
        ckpt_sess_ok(a->resume_token, a->session_id) == 1)
        declared = AGENT_TASK_MODE_TASK;
    if (atk_decide_mode(a->goal, declared, meta->mode, sizeof(meta->mode),
                        meta->mode_reason, sizeof(meta->mode_reason)) != 0) {
        AIRY_FREE(a->gccp_owned);
        AIRY_FREE(a->criteria_owned);
        AIRY_FREE(a->goal_owned);
        if (sink)
            task_emit_fail(sink, "task.submit failed: mode decision");
        else
            JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR, "task.submit failed: mode decision", id);
        return -1;
    }
    return 0;
}

/* GCCP 门禁：显式 confirmed 与按槽位齐备的答案二者其一即可放行。 */
static void gate_answers(cJSON *params, agent_run_task_meta_t *meta,
                         agent_task_missing_slot_t *missing, size_t *missing_count)
{
    cJSON *ans_raw = cJSON_GetObjectItem(params, "gccp_answers");
    const cJSON *answers = cJSON_IsObject(ans_raw) ? ans_raw : NULL;
    cJSON *answers_parsed = NULL;
    if (!answers && cJSON_IsString(ans_raw) && ans_raw->valuestring && ans_raw->valuestring[0]) {
        answers_parsed = cJSON_Parse(ans_raw->valuestring);
        answers = answers_parsed;
    }
    /* gccp_ok 会按槽位齐备重写 *confirmed；不能让它撤销客户端显式声明，
     * 文档契约是"显式 confirmed 与槽位齐备二者其一即可放行"。 */
    bool slot_confirmed = false;
    (void)gccp_ok(answers, &slot_confirmed, missing, AGENT_TASK_MISSING_MAX, missing_count);
    meta->gccp_confirmed = meta->gccp_confirmed || slot_confirmed;
    cJSON_Delete(answers_parsed);
}

/* 续跑请求：原始任务已在暂停前通过裁决与门禁，但令牌必须能在服务端
 * 检查点里找到对应的 paused 回合，否则不予放行。 */
static bool task_is_resume(const task_args_t *a)
{
    return a->resume_token && a->resume_token[0] &&
           ckpt_sess_ok(a->resume_token, a->session_id) == 1;
}

/* C-17 判据门禁：显式声明的 task 必须带可执行判据。 */
static int task_needs_criteria(const task_args_t *a, const agent_run_task_meta_t *meta)
{
    if (task_is_resume(a))
        return 0;
    if (!a->mode_declared || strcmp(meta->mode, AGENT_TASK_MODE_TASK) != 0)
        return 0;
    return criteria_ok(meta->success_criteria) ? 0 : 1;
}

/* 同步回包：取消 / 失败 / 成功三态；失败明细从 result 提取。 */
static void task_finish_sync(airy_sock_t fd, int id, int rc, cJSON *result)
{
    if (rc == 1) {
        run_send_cancel(fd, id, result);
        cJSON_Delete(result);
        return;
    }
    if ((rc != 0 && rc != AIRY_EBUDGET && rc != AGENT_RUN_RC_UNVERIFIED) || !result) {
        const char *detail = NULL;
        const cJSON *failure = NULL;
        if (result) {
            cJSON *resp = cJSON_GetObjectItem(result, "response");
            if (cJSON_IsString(resp) && resp->valuestring && resp->valuestring[0])
                detail = resp->valuestring;
            failure = cJSON_GetObjectItem(result, AIRY_RS_K_FAILURE);
        }
        run_send_fail(fd, id, detail, failure);
        if (result)
            cJSON_Delete(result);
        return;
    }
    JSONRPC_SEND_SUCCESS(fd, result, id);
}

/* 门禁拒绝也落账本，客户端/审计才能区分被拦与请求丢失（best effort）。 */
static void task_reject(const agent_run_task_meta_t *m, const task_args_t *a, const char *st)
{
    ledger_plan(m->task_id, m->plan_id, a->goal ? a->goal : "", m->success_criteria);
    ledger_progress(m->task_id, m->plan_id, "submitted", st);
    ledger_issue(m->task_id, 0, st);
}

/* 同步/流式共用：裁决模式 -> 门禁 -> 引擎；未确认 task 不触达引擎与工具。 */
static void task_submit_common(cJSON *params, int id, airy_sock_t fd,
                               const agent_run_event_sink_t *sink)
{
    task_args_t a;
    if (parse_task_args(params, id, fd, &a) != 0)
        return;

    if (a.resume_token && a.resume_token[0] && !task_is_resume(&a)) {
        AIRY_FREE(a.gccp_owned);
        AIRY_FREE(a.criteria_owned);
        AIRY_FREE(a.goal_owned);
        if (sink)
            task_emit_fail(sink, "Invalid params: resume_token is not resumable");
        else
            JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS,
                               "Invalid params: resume_token is not resumable", id);
        return;
    }

    agent_run_task_meta_t meta;
    AIRY_MEMSET(&meta, 0, sizeof(meta));
    agent_task_gen_id("task", meta.task_id, sizeof(meta.task_id));
    agent_task_gen_id("plan", meta.plan_id, sizeof(meta.plan_id));
    meta.success_criteria = a.success_criteria;
    meta.client = a.client;
    meta.budget_rounds = a.rounds;
    meta.budget_tokens = a.tokens;
    meta.budget_seconds = a.seconds;
    meta.gccp_confirmed = a.gccp_confirmed;
    meta.allow_dangerous = a.allow_dangerous;

    if (task_decide_mode(&a, &meta, id, fd, sink) != 0)
        return;

    agent_task_missing_slot_t missing[AGENT_TASK_MISSING_MAX];
    size_t missing_count = 0;
    gate_answers(params, &meta, missing, &missing_count);

    /* 门禁（唯一判定实现）：关闭时零引擎 / 零工具调用，直接返回
     * needs_intent（gate:lab：`-p` 未确认不得产生任何工具调用事件）。
     * 续跑不再重复门禁：暂停前已确认，令牌本身即门禁通过凭证。 */
    if (!task_is_resume(&a) && !gate_allows(meta.mode, meta.gccp_confirmed)) {
        cJSON *ni = need_intent(&meta, missing, missing_count);
        task_reject(&meta, &a, "needs_intent");
        AIRY_FREE(a.gccp_owned);
        AIRY_FREE(a.criteria_owned);
        AIRY_FREE(a.goal_owned);
        task_send_notice(id, fd, sink, meta.task_id, ni);
        return;
    }

    /* C-17 判据门禁：显式声明 task 必须带可执行判据；缺失/非法一律拒绝进入
     * （零引擎 / 零工具调用），并回补判据示例。服务端自动裁决出的 task 不在此
     * 拒绝——其判据可由计划节点 postcondition 派生，派生失败按 unverified 收尾。 */
    if (task_needs_criteria(&a, &meta)) {
        cJSON *nc = need_criteria_of(
            &meta, "task mode requires at least one valid success criterion");
        task_reject(&meta, &a, "needs_criteria");
        AIRY_FREE(a.gccp_owned);
        AIRY_FREE(a.criteria_owned);
        AIRY_FREE(a.goal_owned);
        task_send_notice(id, fd, sink, meta.task_id, nc);
        return;
    }

    if (task_is_resume(&a) && !ckpt_claim(a.resume_token, a.session_id)) {
        AIRY_FREE(a.gccp_owned);
        AIRY_FREE(a.criteria_owned);
        AIRY_FREE(a.goal_owned);
        if (sink)
            task_emit_fail(sink, "Invalid params: resume_token already consumed");
        else
            JSONRPC_SEND_ERROR(fd, JSONRPC_INVALID_PARAMS,
                               "Invalid params: resume_token already consumed", id);
        return;
    }

    cJSON *result = NULL;
    int rc = agent_run_start(a.goal, a.model, a.history, a.gccp_answers, a.agent_spec,
                               a.agent_file, a.session_id, a.rounds, a.resume_token, &meta, sink,
                               &result);
    AIRY_FREE(a.gccp_owned);
    AIRY_FREE(a.criteria_owned);
    AIRY_FREE(a.goal_owned);
    if (sink) {
        if (result)
            cJSON_Delete(result);
        return;
    }
    task_finish_sync(fd, id, rc, result);
}

static void handle_task_submit(cJSON *params, int id, airy_sock_t client_fd)
{
    task_submit_common(params, id, client_fd, NULL);
}

static void submit_sse(cJSON *params, int id, airy_sock_t client_fd)
{
    rs_sink_ctx_t sink_ctx = {client_fd, 0};
    agent_run_event_sink_t sink = {rs_sink_emit, &sink_ctx};
    task_submit_common(params, id, client_fd, &sink);
}

/* agent.cancel 请求处理：按 session_id 置位取消标志。 */
static void handle_cancel(cJSON *params, int id, airy_sock_t client_fd)
{
    JSONRPC_REQUIRE(params, client_fd, "Missing params", id);
    cJSON *sid = cJSON_GetObjectItem(params, "session_id");
    JSONRPC_REQUIRE(cJSON_IsString(sid) && sid->valuestring && *sid->valuestring, client_fd,
                    "Invalid params: missing session_id", id);
    /* D-13（E-20）：by 为可选发起者自报（多客户端/多入口并存时用于追溯）；
     * 缺省记 client，关机批量取消由引擎记 shutdown。 */
    cJSON *by = cJSON_GetObjectItem(params, "by");
    const char *who = (cJSON_IsString(by) && by->valuestring && by->valuestring[0])
                          ? by->valuestring
                          : "client";
    int rc = agent_run_cancel_by_session(sid->valuestring, who);
    if (rc != AIRY_SUCCESS) {
        SVC_LOG_DEBUG("agent.cancel miss (session=%s, 请求已完成或不存在)", sid->valuestring);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_NOT_FOUND,
                           "No active request with given session_id", id);
        return;
    }
    SVC_LOG_INFO("agent.cancel set (session=%s, by=%s)", sid->valuestring, who);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "status", "cancelling");
    cJSON_AddStringToObject(result, "session_id", sid->valuestring);
    cJSON_AddStringToObject(result, "by", who);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

DAEMON_RPC_SHELL(run, handle_run)
DAEMON_RPC_SHELL(run_cancel, handle_cancel)
/* task.* 对外方法由 gateway 映射为无点方法名（方法分派按首个 '.' 截断）；
 * task.cancel 在 gateway 侧归入 agent.cancel 的同一中止实现（run_cancel），
 * 不另设守护进程入口。 */
DAEMON_RPC_SHELL(task_submit, handle_task_submit)
DAEMON_RPC_SHELL(task_submit_stream, submit_sse)
