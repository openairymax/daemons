// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
/**
 * @file agent_run_loop_exec.c
 * @brief Agent run 循环执行面：审批预检、工具执行与并行委派批次。
 *
 * 承接单工具 shell 执行/审批等待，以及整轮纯委派时的并行子目标派发与
 * 统一记账；失败连败签名判定与重复闸门同域维护，核心循环只经内部契约调用。
 */
#include "agent_run_loop_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* agent_d 侧凭据序列（"a%d"）：tool_d 缺凭据时自生成 "req_" 前缀，
 * 两个命名空间不会撞号。多 run 并发下用原子加保证凭据唯一。
 *
 * 原子走平台层而非 GCC 内建：MSVC 无 `__atomic_*`，此前 windows-build
 * 以 LNK2001（agent_run_loop.obj 未解析 __atomic_add_fetch）判红。计数
 * 取 32 位正区间即可——一条凭据只在一次审批等待窗口内有效，回绕前早已
 * 交出，不复用旧号。 */
static uint64_t run_appr_seq(void)
{
    static airy_atomic_int_t s;
    return (uint64_t)(uint32_t)(airy_atomic_fetch_add(&s, 1) + 1);
}
/* N-9 预检：向 tool_d 申请审批干跑（同一审批序：高危先行、静态其次），
 * 需要交互审批时 agent_d 预生成凭据、向事件流发 control_request（载荷
 * 平铺 request_id/tool/input/timeout_ms，TUI ctl.rs 契约），并返回等待
 * 窗口供 execute 超时对齐。probe 失败按「无需审批」继续——真实执行仍
 * fail-closed，探测故障不会放大成放行。 */
void run_appr_probe(const char *sock, const char *name, const char *args_json,
                           bool allow_dangerous, const char *agent_id, const run_appr_ui_t *ui,
                           char *rid, size_t rid_cap, uint64_t *out_wait_ms)
{
    *out_wait_ms = 0;
    rid[0] = '\0';
    if (!ui || !ui->sink || !ui->sink->emit)
        return;

    cJSON *params = cJSON_CreateObject();
    if (!params)
        return;
    cJSON_AddStringToObject(params, "tool_id", name);
    cJSON_AddBoolToObject(params, "allow_dangerous", allow_dangerous);
    if (agent_id && agent_id[0])
        cJSON_AddStringToObject(params, "agent_id", agent_id);
    cJSON *pargs = cJSON_Parse(args_json && args_json[0] ? args_json : "{}");
    if (!pargs)
        pargs = cJSON_CreateObject();
    cJSON_AddItemToObject(params, "params", pargs);
    char *params_str = cJSON_PrintUnformatted(params);
    cJSON_Delete(params);
    if (!params_str)
        return;

    /* 干跑是纯静态检查，预算内必回；独立小上限避免拖住工具预算。 */
    char *resp = NULL;
    int rc = daemon_rpc_call(sock, "approval_probe", params_str, &resp,
                             AGENT_RUN_PROBE_TIMEOUT_MS);
    AIRY_FREE(params_str);
    cJSON *root = (rc == AIRY_SUCCESS) && resp ? cJSON_Parse(resp) : NULL;
    AIRY_FREE(resp);
    if (!root)
        return;
    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (!cJSON_IsObject(result))
        result = root;
    cJSON *needed = cJSON_GetObjectItem(result, "needed");
    cJSON *tmo = cJSON_GetObjectItem(result, "timeout_ms");
    if (!cJSON_IsTrue(needed)) {
        cJSON_Delete(root);
        return;
    }
    uint64_t wait_ms = cJSON_IsNumber(tmo) && tmo->valueint > 0 ? (uint64_t)tmo->valueint : 0;
    cJSON_Delete(root);

    snprintf(rid, rid_cap, "a%llu", (unsigned long long)run_appr_seq());
    *out_wait_ms = wait_ms;

    char fit[160];
    run_fit(fit, sizeof(fit), args_json ? args_json : "");
    cJSON *ev = cJSON_CreateObject();
    if (ev) {
        cJSON_AddStringToObject(ev, AIRY_RS_K_REQUEST_ID, rid);
        cJSON_AddStringToObject(ev, AIRY_RS_K_TOOL, name);
        cJSON_AddStringToObject(ev, AIRY_RS_K_INPUT, fit);
        cJSON_AddNumberToObject(ev, AIRY_RS_K_TIMEOUT_MS, (double)wait_ms);
        agent_run_emit_event(ui->sink, ui->seq, ui->run_id, ui->sess,
                             AIRY_RS_TYPE_CONTROL_REQUEST, ev);
    }
}

/* 单个工具执行：tool_d.execute_tool（结果文本化，失败转 Error: 前缀）。
 * out_code 只回填工具服务自报的错误码（成功/未报则为 0）：C-16 用它识别
 * EPERM/EACCES（策略拒绝）与 ENOTSUP（无处理器），据此撤销目录条目；
 * 传输层失败不填码，避免把「服务不可达」误判成策略拒绝。
 *
 * R11：session 的取消令牌随调用下探。取消时客户端立即脱身，不等工具预算
 * 跑满；tool_d 侧按自身执行预算收尾，回执因连接关闭而丢弃，不影响审计。
 *
 * N-9：ui 非空时先做审批预检——需要交互审批则先亮凭据（control_request
 * 帧）再带同一凭据执行，RPC 超时扩入等待窗口；否则凭据缺位，等待窗口为
 * 零，时序与旧版一致。 */
int run_tool_exec(const char *name, const char *args_json, char **out_text,
                            int *out_code, bool allow_dangerous, airy_cancel_token_t *tok,
                            const char *agent_id, const char *audit_id, const run_appr_ui_t *ui)
{
    *out_text = NULL;
    *out_code = 0;

    char sock[AGENT_RUN_SOCK_BUF];
    snprintf(sock, sizeof(sock), "%s", airy_runtime_dir_socket("tool.sock"));
    char rid[32];
    uint64_t wait_ms = 0;
    run_appr_probe(sock, name, args_json, allow_dangerous, agent_id, ui, rid, sizeof(rid),
                   &wait_ms);

    char *params_str = run_tool_params(name, args_json, allow_dangerous, agent_id, audit_id,
                                       rid[0] ? rid : NULL);
    if (!params_str)
        return -1;

    char *resp = NULL;
    int rc = daemon_rpc_call_cancelable(sock, "execute_tool", params_str, &resp,
                                        (uint32_t)(AGENT_RUN_TOOL_TIMEOUT_MS + wait_ms), tok,
                                        NULL, NULL);
    AIRY_FREE(params_str);
    if (rc != AIRY_SUCCESS || !resp) {
        AIRY_FREE(resp);
        *out_text = run_fail_text(rc);
        return -1;
    }

    cJSON *root = cJSON_Parse(resp);
    AIRY_FREE(resp);
    if (!root) {
        *out_text = AIRY_STRDUP("Tool service returned invalid response");
        return -1;
    }
    /* daemon_rpc_call 已解包 JSON-RPC 外层：resp 即 {"success","err_code",
     * "output","error","exit_code","error_code"}（与 cli_chat_tools.c 同源；
     * 兼容未解包信封——有 "result" 先下钻）。 */
    cJSON *result = cJSON_GetObjectItem(root, "result");
    if (!cJSON_IsObject(result))
        result = root;
    int tool_ok = 0;
    char *text = result ? run_tool_text(result, out_code, &tool_ok) : NULL;
    if (!text)
        text = AIRY_STRDUP("Tool execution returned no result");
    *out_text = text;
    cJSON_Delete(root);
    return tool_ok ? 0 : -1;
}

/* 连败计数更新（C-1 熔断）：成功清零、失败累加；返回是否达到阈值。 */
int fail_streak_inc(int *streak, int tool_rc)
{
    *streak = (tool_rc == 0) ? 0 : *streak + 1;
    return *streak >= AGENT_RUN_TOOL_FAIL_LIMIT;
}

/* 调用签名：工具名与原始参数做 FNV-1a 64 位散列。整串比较需要无界缓冲，
 * 截断比较又会把长参数的不同调用误判成同一调用，故只存散列。 */
uint64_t run_call_sig(const char *name, const char *args)
{
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = name; p && *p; p++)
        h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    h = (h ^ '|') * 1099511628211ULL;
    for (const char *p = args; p && *p; p++)
        h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    return h;
}

/* 同调用连败计数（C-14）：失败且与上次同一签名则累加，否则重置为 1；
 * 任一成功清零。返回累计次数，供换路阈值与 trace 标注使用。 */
int run_repeat_bump(uint64_t *last, int *repeat, uint64_t sig, int tool_rc)
{
    if (tool_rc == 0) {
        *last = 0;
        *repeat = 0;
        return 0;
    }
    if (*repeat > 0 && *last == sig) {
        (*repeat)++;
    } else {
        *last = sig;
        *repeat = 1;
    }
    return *repeat;
}

/* 换路闸门（C-14）：同一调用已连续失败达到阈值时，拒绝再次以相同参数执行，
 * 把「换策略」从提示词建议升为机制约束。 */
int repeat_blocked(uint64_t last, int repeat, uint64_t sig)
{
    return repeat >= AGENT_RUN_TOOL_SWITCH_REPEAT && sig == last;
}

static void *run_par_main(void *arg)
{
    run_par_job_t *j = (run_par_job_t *)arg;
    uint64_t t0 = airy_time_ms();

    sub_depth_seed(j->depth_base);
    j->rc = sub_task_run(&j->q, &j->o);
    j->ms = airy_time_ms() - t0;
    return NULL;
}

/* 批次骨架：n 个工作项各自起线程，全部 join 后才返回。线程创建失败时在
 * 本线程内联执行同一工作体——任务不能因为资源紧张被静默丢弃。 */
void run_par_run_all(run_par_job_t *jobs, airy_thread_t *th, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (!jobs[i].q.args && !jobs[i].fn)
            continue;
        if (jobs[i].fn && airy_platform_thread_create(&th[i], jobs[i].fn, &jobs[i]) == 0) {
            jobs[i].ran = 1;
        } else if (jobs[i].fn) {
            jobs[i].fn(&jobs[i]);
        }
    }
    for (i = 0; i < n; i++) {
        if (jobs[i].ran)
            airy_platform_thread_join(th[i], NULL);
    }
}

static void run_par_fill(loop_ctx_t *r, run_par_job_t *j, const agent_run_event_sink_t *sink)
{
    j->fn = run_par_main;
    j->q.args = j->tc.targs;
    j->q.model = r->args->model;
    j->q.session = r->args->session;
    j->q.sink = sink;
    j->q.seq = run_seqp(r);
    j->q.run_id = r->run_id;
    j->q.sess_id = r->sess;
    j->q.agent_id = r->args->agent_id;
    j->q.audit_id = r->args->audit_id;
    j->q.token_cap = tokens_resolve(r->args->token_budget);
    j->q.allow_dangerous = r->args->allow_dangerous;
    j->depth_base = sub_depth();
}

/* 用量入账与串行路径同口径：无论是否因熔断被跳过回填，消耗过的 token
 * 都要记账——并发批次里这一步已经发生，不能装作没跑。 */
void run_par_book(loop_ctx_t *r, run_par_job_t *j)
{
    if (!r || !r->out || !j || j->accounted)
        return;
    j->accounted = 1;
    r->out->tokens += j->o.tokens;
    r->out->tokens_in += j->o.tokens_in;
    r->out->tokens_out += j->o.tokens_out;
    r->out->llm_ms += j->o.llm_ms;
    r->out->tool_ms += j->o.tool_ms + j->ms;
    r->out->cost += j->o.cost;
}

/* 返回 1 表示该委派按取消收尾（调用方停止后续入账）。 */
static int run_par_merge(loop_ctx_t *r, run_par_job_t *j)
{
    run_tc_t *c = &j->tc;

    run_par_book(r, j);
    if (j->rc == AIRY_ECANCELLED) {
        r->user_cancel = 1;
        run_tc_cancel(r, c);
        AIRY_FREE(j->o.text);
        j->o.text = NULL;
        return 1;
    }
    c->res = j->o.text;
    j->o.text = NULL;
    c->erc = j->rc == 0 ? 0 : -1;
    return 0;
}

int run_all_sub(cJSON *calls, int n)
{
    for (int i = 0; i < n; i++) {
        cJSON *tc = cJSON_GetArrayItem(calls, i);
        cJSON *fn = cJSON_GetObjectItem(tc, "function");
        cJSON *nm = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
        if (!cJSON_IsString(nm) || !sub_is_tool(nm->valuestring))
            return 0;
    }
    return 1;
}

/* 整轮委派并行执行；返回熔断是否触发。 */
int tool_parallel(loop_ctx_t *r, cJSON *calls, int n)
{
    run_par_job_t *jobs = (run_par_job_t *)AIRY_CALLOC((size_t)n, sizeof(*jobs));
    airy_thread_t *th = (airy_thread_t *)AIRY_CALLOC((size_t)n, sizeof(*th));
    agent_run_event_sink_t par = {0};
    airy_mtx_t mtx;
    int i, cancel = 0;

    if (!jobs || !th) {
        AIRY_FREE(jobs);
        AIRY_FREE(th);
        return r->fused;
    }
    airy_mtx_init(&mtx);
    par.emit = r->args->sink ? r->args->sink->emit : NULL;
    par.ud = r->args->sink ? r->args->sink->ud : NULL;
    par.lock = &mtx;

    /* 阶段一：按调用顺序解析并广播 tool_start / 目录缺失 / 重复闸门。 */
    for (i = 0; i < n; i++) {
        run_tc_t *c = &jobs[i].tc;
        run_tc_head(r, c, cJSON_GetArrayItem(calls, i));
        if (!run_cat_has(r->catalog, c->tname)) {
            run_tc_miss(r, c);
            continue;
        }
        if (c->blocked) {
            run_tc_block(r, c);
            continue;
        }
        run_par_fill(r, &jobs[i], &par);
    }
    /* 阶段二：起线程跑到收口（并发窗口在此闭合）。 */
    run_par_run_all(jobs, th, n);
    /* 阶段三：按调用顺序记账与落盘，父模型看到的工具消息顺序不被调度打乱。 */
    for (i = 0; i < n && !r->fused && !cancel; i++) {
        if (jobs[i].q.args) {
            if (run_par_merge(r, &jobs[i])) {
                cancel = 1;
                i++;
                break;
            }
        }
        run_tc_acct(r, &jobs[i].tc);
        run_tc_rec(r, &jobs[i].tc);
    }
    /* 熔断/取消后已执行但未落盘的子任务：用量照记，正文释放。 */
    for (; i < n; i++) {
        if (!jobs[i].q.args)
            continue;
        run_par_book(r, &jobs[i]);
        AIRY_FREE(jobs[i].o.text);
        jobs[i].o.text = NULL;
    }

    airy_mtx_destroy(&mtx);
    AIRY_FREE(jobs);
    AIRY_FREE(th);
    return r->fused;
}
