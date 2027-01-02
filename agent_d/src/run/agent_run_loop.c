// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop.c
 * @brief Agent run 工具循环核心（ReAct，M1-1a 引擎下沉）。
 *
 * 自 gateway_dispatch_llm.c 迁移：LLM complete_stream -> 增量正文即时上屏 +
 * tool_calls -> tool_d 执行 -> 回填上下文 -> 继续。核心保留单轮推进、
 * 事件序号/发送、用量记账与最终收口；策略、执行、种子、目录协商与单次
 * 工具调用分别拆在同目录兄弟翻译单元，共享契约见 agent_run_loop_internal.h。
 */

#include "agent_run_loop_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* reasoning 跨轮累积：各轮以换行连接；扩容失败保留已有内容不阻断。 */
static void run_reason_add(loop_ctx_t *r, const char *add)
{
    size_t old = r->reason ? strlen(r->reason) : 0, cap = old + strlen(add) + 2;
    char *np = (char *)AIRY_REALLOC(r->reason, cap);
    if (!np)
        return;
    r->reason = np;
    snprintf(np + old, cap - old, old > 0 ? "\n%s" : "%s", add);
}

/* 事件序号取用点：嵌套 run（子任务）沿用父计数器，两条链的帧不能撞号。 */
uint64_t *run_seqp(loop_ctx_t *r)
{
    return r->args->seq_ext ? r->args->seq_ext : &r->seq;
}

/* 事件投递：agent_run_emit_event 自行处理无 sink / 建包失败时的载荷释放。 */
void run_ev_send(loop_ctx_t *r, const char *type, cJSON *ev)
{
    agent_run_emit_event(r->args->sink, run_seqp(r), r->run_id, r->sess, type, ev);
}

/* 释放一次流消费的产物（已接管字段调用方先行摘除）。 */
static void stream_res_free(agent_stream_result_t *sr)
{
    AIRY_FREE(sr->text);
    AIRY_FREE(sr->reason);
    if (sr->tools)
        cJSON_Delete(sr->tools);
    AIRY_MEMSET(sr, 0, sizeof(*sr));
}

/* 上游失败：回填原始码与文案供终态帧，返回终局失败码。 */
static int llm_fail_fill(loop_ctx_t *r, int lrc, agent_stream_result_t *sr)
{
    /* 上游失败必须带着原始码与文案离开本函数：以前只记日志并返回 -1，
     * 终态帧只能兜底成「tool loop exhausted or LLM service error」，
     * 客户端把它渲染成「未知错误」。 */
    int ec = sr->upstream_code ? sr->upstream_code
                               : (sr->error_code ? sr->error_code : lrc);
    const char *detail = sr->error_msg[0] ? sr->error_msg : airy_err_str(ec);
    /* 分类必须吃负码：错误码全为负，曾经的 ec > 0 守卫让任何失败都判不出
     * 传输层，客户端只能把上游不可达当成业务错误。 */
    int transport = ec != 0 && airy_err_class_of(ec) == AIRY_ERR_CLASS_TRANSPORT;
    if (!detail || !detail[0])
        detail = "no detail from provider";
    r->out->fail_transport = transport;
    /* 真实上游码（'E' 帧 data.err）单独回填：协议信封码（-32603/-32602）
     * 无法区分瞬时故障与配置错误，重试语义只能按真实码判定。 */
    r->out->fail_code = sr->upstream_code;
    if (transport)
        snprintf(r->out->fail_msg, sizeof(r->out->fail_msg),
                 "LLM service unreachable (code=%d): %s", ec, detail);
    else
        snprintf(r->out->fail_msg, sizeof(r->out->fail_msg),
                 "LLM request failed (code=%d): %s", ec, detail);
    SVC_LOG_ERROR("agent.run: llm stream failed (rc=%d, ec=%d, msg=%s, session=%s)", lrc,
                  sr->error_code, sr->error_msg, r->sess ? r->sess : "?");
    stream_res_free(sr);
    return AGENT_RUN_RC_LLM_FAIL;
}

/* 记账：tokens/成本累积与 reasoning 拼接。reason 不在此释放——assistant
 * 回填还要把本轮 reasoning_content 原样带回上下文（见 llm_append_asst）。 */
static void usage_record(loop_ctx_t *r, agent_stream_result_t *sr)
{
    r->out->tokens += sr->tokens;
    r->out->tokens_in += sr->prompt_tokens;
    r->out->tokens_out += sr->completion_tokens;
    r->out->cost += sr->cost;
    if (sr->reason && sr->reason[0])
        run_reason_add(r, sr->reason);
}

/* 空数组与「无 tool_calls」同义：释放后按无工具处理。 */
static cJSON *llm_take_calls(cJSON *tools)
{
    if (tools && cJSON_GetArraySize(tools) == 0) {
        cJSON_Delete(tools);
        return NULL;
    }
    return tools;
}

/* 回填 assistant 消息（含 tool_calls 副本与 reasoning_content）并记台账。
 * 推理型端点要求 assistant 轮的 reasoning_content 在多轮重发时原样回传，
 * 丢弃会招致上游 400（providers envelope.c 同口径），也让下一轮丢失思考链。 */
static void llm_append_asst(loop_ctx_t *r, agent_stream_result_t *sr, const cJSON *calls)
{
    cJSON *am = cJSON_CreateObject();
    cJSON_AddStringToObject(am, "role", "assistant");
    cJSON_AddStringToObject(am, "content", sr->text ? sr->text : "");
    if (sr->reason && sr->reason[0])
        cJSON_AddStringToObject(am, "reasoning_content", sr->reason);
    if (calls)
        cJSON_AddItemToObject(am, "tool_calls", cJSON_Duplicate(calls, 1));
    cJSON_AddItemToArray(r->messages, am);
    agent_ledger_add(&r->lg, "assistant", sr->text ? sr->text : "", (size_t)sr->tokens, am);
    AIRY_FREE(sr->reason);
    sr->reason = NULL;
}

/* 单轮 LLM：建参 → 流式收流 → 取产物 → 回填 assistant 消息与台账。
 * 返回 1 终局回复（正文已移交 r->text）、0 有待执行工具、-1 失败。 */
static int run_llm_round(loop_ctx_t *r, cJSON **tool_calls)
{
    *tool_calls = NULL;
    char *params = mk_llm_params(r->args->model, r->messages, r->catalog,
                                        r->cat_src != NULL);
    if (!params)
        return -1;

    agent_stream_t st;
    run_delta_ctx_t dctx = {r->args->sink, run_seqp(r), r->run_id, r->sess};
    agent_stream_sink_t ssink = {run_emit_delta, &dctx};
    agent_stream_init(&st, &ssink);

    uint64_t t0 = airy_time_ms();
    int lrc = rpc_stream_idle(r->llm_sock, "complete_stream", params, agent_stream_on_chunk, &st,
                              AGENT_RUN_LLM_TIMEOUT_MS, AGENT_RUN_LLM_TOTAL_MS);
    r->out->llm_ms += airy_time_ms() - t0;
    AIRY_FREE(params);
    agent_stream_finish(&st);

    agent_stream_result_t sr;
    agent_stream_take(&st, &sr);
    agent_stream_free(&st);
    if (lrc != AIRY_SUCCESS || sr.error_code != 0)
        return llm_fail_fill(r, lrc, &sr);

    usage_record(r, &sr);
    cJSON *calls = llm_take_calls(sr.tools);
    llm_append_asst(r, &sr, calls);

    if (calls) {
        AIRY_FREE(sr.text);
        *tool_calls = calls;
        return 0;
    }
    r->text = sr.text;
    return 1;
}

/* 单轮推进：一轮 LLM 收流 + 本轮全部工具调用。返回 1 继续下一轮、0 终局
 * 回复已就绪（正文在 r->text）、-1 失败、熔断返回 AGENT_RUN_RC_TOOL_FUSE
 * （收尾文案写入 r->text）。 */
static int run_step(loop_ctx_t *r)
{
    cJSON *calls = NULL;
    char msg[384];
    int st = run_llm_round(r, &calls);
    /* run_llm_round：1 终局正文、0 有待执行工具、其余为终局失败码
     * （-1 内部错误 / AGENT_RUN_RC_LLM_FAIL 上游）。失败码原样上抛，
     * 不可压成 -1，否则错误明细与分类在终态帧处丢失。 */
    if (st == 1)
        return 0;
    if (st != 0)
        return st;

    int n = cJSON_GetArraySize(calls);
    /* P1-7：整轮都是委派且不少于两条时才并行，其余保持原串行路径。 */
    if (n >= RUN_PAR_MIN && n <= AGENT_SUB_CONC_CAP && run_all_sub(calls, n))
        tool_parallel(r, calls, n);
    else
        for (int k = 0; k < n && !r->fused && !r->user_cancel; k++)
            run_tool_one(r, cJSON_GetArrayItem(calls, k));
    cJSON_Delete(calls);
    /* R11：取消不是故障。返回 1 让主循环在下一轮起点按取消收口，
     * 不记熔断、不产出失败载荷。 */
    if (r->user_cancel || !r->fused)
        return 1;

    /* C-1 熔断终局：止损退出（不再消耗 LLM 轮次），原因经 text 回传，
     * engine 侧 error 事件与 response 复用。 */
    snprintf(msg, sizeof(msg),
             "Tool execution failed %d times in a row; further attempts stopped (%s)",
             r->streak, r->fuse);
    r->text = AIRY_STRDUP(msg);
    return AGENT_RUN_RC_TOOL_FUSE;
}

/* 运行态初始化：绑定参数/产物并装配消息、目录、拒绝表与种子。 */
static int run_loop_init(loop_ctx_t *r, const agent_run_loop_args_t *args,
                         agent_run_loop_result_t *out)
{
    AIRY_MEMSET(r, 0, sizeof(*r));
    AIRY_MEMSET(out, 0, sizeof(*out));
    r->args = args;
    r->out = out;
    r->sess = args->session ? args->session->session_id : NULL;
    r->run_id = args->session ? args->session->run_id : NULL;
    r->ckpt_key = args->ckpt_key;
    snprintf(r->llm_sock, sizeof(r->llm_sock), "%s", airy_runtime_dir_socket("llm.sock"));
    agent_ledger_init(&r->lg, r->sess);

    if (args->resume_token && resume_usage(args->resume_token, &r->resume_used,
                                               &r->resume_tokens)) {
        out->rounds_used = r->resume_used;
    }
    r->trace = cJSON_CreateArray();
    r->catalog = cJSON_CreateArray();
    r->cat_denied = cJSON_CreateArray();
    if (r->trace && r->catalog && r->cat_denied && run_seed(r) == 0)
        return 0;
    cJSON_Delete(r->messages);
    cJSON_Delete(r->trace);
    cJSON_Delete(r->catalog);
    cJSON_Delete(r->cat_denied);
    return -1;
}

/* 停止原因（N-7）：done / cancelled 之外一律复用失败原因词表，保证
 * run_end / result / error 三处同源；显式轮次上限与 token 预算分开表述。 */
static const char *run_stop_reason(int rc, int cancelled, int hit_tokens, int hit_seconds,
                                   int denied, int fail_code, int fail_transport)
{
    if (cancelled || rc == 1)
        return AIRY_RS_STOP_CANCELLED;
    if (rc == 0)
        return AIRY_RS_STOP_DONE;
    if (rc == AIRY_EBUDGET)
        return (hit_tokens || hit_seconds) ? AIRY_RS_REASON_BUDGET : AIRY_RS_STOP_ROUNDS;
    return fail_classify(rc, denied, fail_code, fail_transport).reason;
}

/* 主轮次推进（N-7）：limit<=0 不设上限，运行到完成；每轮先查取消与 token
 * 预算，再由 run_step 推进一步。r->more 表示到点暂停时模型仍在推进（可
 * 续跑），r->hit_tokens 区分 token 越限与显式轮次到点。 */
/* O-2：初始轮次闸门。limit>0 用调用方上限；AUTO 一律套 512 绝对上限，
 * token 预算（默认 1M）是更早触发的第一道阀，轮次上限是兜底第二道阀，
 * 两道都按「到点暂停 + 可续跑」收口，长任务不会被判失败。 */
int rounds_guard_initial(int limit, uint64_t tokens)
{
    if (limit > 0)
        return limit;
    (void)tokens;
    return AGENT_RUN_ROUNDS_SAFE;
}

/* O-2：用量可见性判定。返回 1 表示「连续 N 轮 out->tokens 未增长，token
 * 安全阀无法止损，应启用轮次上限」；用量一旦增长即清零计数。 */
int rounds_usage_stalled(int *stall, uint64_t *last_usage, uint64_t used)
{
    if (used > *last_usage) {
        *last_usage = used;
        *stall = 0;
        return 0;
    }
    return ++*stall >= AGENT_RUN_ROUNDS_USAGE_GRACE;
}

static int rounds_guard(int limit, int base, uint64_t tokens,
                        agent_run_loop_result_t *out)
{
    int guard = rounds_guard_initial(limit, tokens);
    if (limit <= 0)
        return guard;
    int left = limit - base;
    if (left <= 0) {
        SVC_LOG_INFO("agent.run: round budget already spent (limit=%d used=%d)", limit, base);
        out->rounds_used = base;
        return 0;
    }
    return left;
}

static int run_loop_rounds(loop_ctx_t *r, agent_run_loop_result_t *out, int limit,
                           uint64_t tokens, long seconds)
{
    int rc = -1;
    int stopped = 0;
    const int base = r->resume_used > 0 ? r->resume_used : 0;
    /* 安全上限（O-2）：AUTO 一律套 512 轮绝对上限，token 预算是更早触发
     * 的阀；provider 不回 usage 时 token 阀无法止损，仅补一条告警留证，
     * 上限本身不变。到点按 budget 暂停 + 可续跑，不把长任务判失败。 */
    r->more = 0;
    int guard = rounds_guard(limit, base, tokens, out);
    if (limit > 0 && guard == 0)
        return 0;
    const uint64_t deadline = seconds > 0 ? airy_time_ms() + (uint64_t)seconds * 1000ull : 0;
    const int usage_cap_pending = (limit <= 0 && tokens > 0);
    uint64_t last_usage = 0;
    int usage_stall = 0;

    for (int i = 0; guard <= 0 || i < guard; i++) {
        if (deadline && airy_time_ms() >= deadline) {
            SVC_LOG_INFO("agent.run: wall budget reached (seconds=%ld round=%d)", seconds,
                         base + i + 1);
            r->hit_seconds = 1;
            r->more = 1;
            stopped = 1;
            break;
        }
        /* 边界检查点与令牌复用同一轮次口径：先更新产物再进轮。 */
        out->rounds_used = base + i + 1;
        if (agent_run_is_cancelled(r->args->session)) {
            SVC_LOG_INFO("agent.run: cancelled by user (session=%s)", r->sess ? r->sess : "?");
            rc = 1;
            r->cancelled = 1;
            stopped = 1;
            break;
        }
        /* token 安全阀只挡下一轮：已完成轮次的产物照常移交，命中按 budget
         * 暂停并下发续跑令牌，而不是把已做的工作当失败丢弃。 */
        if (i > 0 && tokens > 0) {
            if (r->resume_tokens + out->tokens >= tokens) {
                SVC_LOG_INFO("agent.run: token budget reached (limit=%llu used=%llu round=%d)",
                             (unsigned long long)tokens,
                             (unsigned long long)(r->resume_tokens + out->tokens), i + 1);
                r->hit_tokens = 1;
                r->more = 1;
                stopped = 1;
                break;
            }
            if (usage_cap_pending &&
                rounds_usage_stalled(&usage_stall, &last_usage, r->resume_tokens + out->tokens)) {
                /* 用量不可见：token 阀无法止损，启用轮次安全上限。 */
                guard = AGENT_RUN_ROUNDS_SAFE;
                SVC_LOG_WARN("agent.run: usage stopped growing for %d rounds — token valve "
                             "ineffective, safety round cap %d applied",
                             usage_stall, guard);
            }
        }
        agent_ledger_fit(&r->lg, r->messages);

        /* C-16：每轮采样一次工具目录（≤1 次 list_tools），失败回落静态
         * bootstrap 并以 catalog_source=static 事件对客户端可见。 */
        catalog_load(r);
        int st = run_step(r);
        if (st != 1) {
            rc = st;
            stopped = 1;
            break;
        }
    }
    /* 「还有活」只由自然走完（rc 未被终止码改写）推出：失败与取消都
     * 必须先归零，否则前面某轮的成功会把终局篡改成预算暂停。 */
    if (limit <= 0 && guard > 0 && rc == -1 && out->rounds_used >= (uint64_t)(base + guard))
        SVC_LOG_WARN("agent.run: safety round cap reached (%d rounds); pausing resumable",
                     guard);
    if (!stopped && rc == -1)
        r->more = 1;
    return rc;
}

/* affected_node 只留工具 id；附带错误文本由 trace 承载。 */
static void run_loop_fuse(const loop_ctx_t *r, agent_run_loop_result_t *out)
{
    if (!r->fused)
        return;
    const char *sep = strchr(r->fuse, ':');
    size_t n = sep ? (size_t)(sep - r->fuse) : strlen(r->fuse);
    if (n >= sizeof(out->fail_node))
        n = sizeof(out->fail_node) - 1;
    AIRY_MEMCPY(out->fail_node, r->fuse, n);
    out->fail_node[n] = '\0';
}

/* D-12：终态收口。暂停（含预算耗尽与可重试的 provider 故障）保留可续跑
 * 条目并写入含已执行步骤的令牌；其余终态删除条目。退出排水期由检查点
 * 模块保留为 paused。 */
static void run_loop_ckpt(loop_ctx_t *r, agent_run_loop_result_t *out, int cancelled, int rc)
{
    const char *key = run_ckpt_key(r);
    bool paused;

    if (!key || !key[0])
        return;
    paused = !cancelled && (r->more || rc == AIRY_EBUDGET ||
                            (rc == AGENT_RUN_RC_LLM_FAIL &&
                             fail_retryable(rc, out->fail_code, out->fail_transport)));
    if (paused && !out->resume_token) {
        /* 故障暂停同样要能把最后一个工具边界交还客户端，否则只能重跑。 */
        out->resume_token = run_resume_emit(r);
    }
    if (paused && out->resume_token) {
        agent_ckpt_save(key, r->sess, out->rounds_used, out->rounds_limit,
                        cJSON_GetArraySize(r->trace), "", out->resume_token,
                        r->args->criteria, r->args->plan);
        agent_ckpt_pend(key);
    } else {
        agent_ckpt_done(key);
    }
}

/* 终局码（含取消与预算耗尽）移交产物，失败路径就地释放；计量已直写 out。 */
static int run_loop_fin(loop_ctx_t *r, agent_run_loop_result_t *out, int rc)
{
    agent_ledger_free(&r->lg);
    cJSON_Delete(r->messages);
    cJSON_Delete(r->catalog);
    cJSON_Delete(r->cat_denied);
    if (rc >= 0 || rc == AIRY_EBUDGET) {
        out->trace = r->trace;
        out->text = r->text;
        out->reason = r->reason;
        return rc;
    }
    cJSON_Delete(r->trace);
    AIRY_FREE(r->text);
    AIRY_FREE(r->reason);
    return rc;
}

int agent_run_tool_loop(const agent_run_loop_args_t *args, agent_run_loop_result_t *out)
{
    loop_ctx_t r;
    int rc;

    if (!args || !out)
        return -1;
    if (run_loop_init(&r, args, out) != 0)
        return -1;

    const int limit = rounds_resolve(args->rounds);
    out->rounds_limit = limit;
    rc = run_loop_rounds(&r, out, limit, tokens_resolve(args->token_budget),
                         args->seconds_budget);
    if (rc == AGENT_RUN_RC_TOOL_FUSE && r.fused)
        run_loop_fuse(&r, out);
    out->fail_denied = r.denied;

    /* 轮次/token 预算耗尽不是崩溃：模型仍在推进（每轮都在调用工具），只是
     * 未收敛。如实给出终局码与可读原因，并令 trace 随结果移交——此前这里
     * rc 停在 -1，整轮产物被当作失败丢弃，调用方只得到一句通用错误。 */
    if (r.more) {
        rc = AIRY_EBUDGET;
        /* 暂停即可续跑：令牌自包含已执行步骤，客户端不必重发历史。
         * 令牌必须在写入预算耗尽提示之前生成：该提示是终态文案，不是
         * 待续目标，写进 pending 会让续跑种子丢掉真正的语义。 */
        out->resume_token = run_resume_emit(&r);
        if (!r.text)
            r.text = AIRY_STRDUP(r.hit_tokens
                                     ? "Token budget exhausted; resume with the returned token"
                                     : (r.hit_seconds
                                            ? "Time budget exhausted; resume with the returned token"
                                            : "Tool round budget exhausted; resume with the "
                                              "returned token"));
    }
    out->stop_reason = run_stop_reason(rc, r.cancelled, r.hit_tokens, r.hit_seconds,
                                       r.denied, out->fail_code, out->fail_transport);
    run_loop_ckpt(&r, out, r.cancelled, rc);
    return run_loop_fin(&r, out, rc);
}
