/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_job.c
 * @brief C-11 作业句柄核心：引用计数、后台执行线程与对外状态机。
 */

#include "tool_job_int.h"

#include <stdio.h>
#include <string.h>

#include "airy_memory.h"
#include "error.h"
#include "io.h"
#include "job/tool_audit.h"
#include "platform_process.h"
#include "platform_time.h"
#include "svc_logger.h"
#include "tool_service.h"

static void job_put(tooljob_t *j)
{
    int dead;

    airy_mtx_lock(&j->lock);
    dead = (--j->refs <= 0);
    airy_mtx_unlock(&j->lock);
    if (!dead)
        return;
    for (int i = 0; i < TOOL_JOB_SLOTS; i++)
        job_release(j->slots[i]);
    airy_mtx_destroy(&j->lock);
    AIRY_FREE(j);
}

static struct job_entry *job_get(tooljob_t *j, const char *id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
        if (j->slots[i] && strcmp(j->slots[i]->info.id, id) == 0)
            return j->slots[i];
    }
    return NULL;
}

/* 结果码 → 作业终态；同步落账与异步收尾共用同一映射。 */
static tool_job_state_t job_state_for(const tool_result_t *res)
{
    if (res->err_code == 0)
        return TOOL_JOB_DONE;
    if (res->err_code == AIRY_ERR_CANCELED)
        return TOOL_JOB_CANCELLED;
    if (res->err_code == AIRY_ETIMEDOUT || res->err_code == AIRY_ERR_TIMEOUT)
        return TOOL_JOB_TIMED_OUT;
    return TOOL_JOB_FAILED;
}

/* 结果落账（锁内调用）：仅当未被协作取消时写入终态。 */
static void job_fill(tooljob_t *j, struct job_entry *e, int rc, tool_result_t *res)
{
    if (e->cancel) {
        e->info.finished_ms = airy_time_wall_ms();
        e->info.state = TOOL_JOB_CANCELLED;
        e->info.err_code = AIRY_ERR_CANCELED;
        e->info.error = job_dup("job cancelled by client");
        e->thread_done = 1;
        job_save(j, &e->info);
        return;
    }
    e->info.finished_ms = airy_time_wall_ms();
    if (res) {
        e->info.err_code = res->err_code;
        e->info.exit_code = res->exit_code;
        e->info.output = job_dup(res->output);
        e->info.error = job_dup(res->error);
        tool_audit_sum(res->output, e->info.output_sum, sizeof(e->info.output_sum));
        if (res->approval[0])
            snprintf(e->info.approval, sizeof(e->info.approval), "%s", res->approval);
        if (res->sandbox[0])
            snprintf(e->info.sandbox, sizeof(e->info.sandbox), "%s", res->sandbox);
        e->info.state = job_state_for(res);
    } else {
        e->info.state = TOOL_JOB_FAILED;
        e->info.err_code = rc ? rc : AIRY_ERR_GENERIC_FAIL;
        e->info.error = job_dup(airy_err_str(e->info.err_code));
    }
    e->thread_done = 1;
    job_save(j, &e->info);
    SVC_LOG_INFO("tool job %s finished: state=%s tool=%s", e->info.id,
                 tooljob_state(e->info.state), e->info.tool_id);
}

static void *job_worker(void *arg)
{
    struct job_entry *e = arg;
    tooljob_t *j = e->jobs;
    tool_execute_request_t req;
    tool_result_t *res = NULL;
    int rc;

    AIRY_MEMSET(&req, 0, sizeof(req));
    req.tool_id = e->info.tool_id;
    req.params_json = e->params;
    req.agent_id = (e->principal && e->principal[0]) ? e->principal : NULL;
    req.audit_id = e->info.agent_id[0] ? e->info.agent_id : NULL;
    req.timeout_sec = e->info.timeout_sec;
    req.allow_dangerous = e->allow_dangerous;
    req.cancel_token = &e->cancel_token;
    rc = j->run(j->ctx, &req, &res);
    airy_mtx_lock(&j->lock);
    job_fill(j, e, rc, res);
    airy_mtx_unlock(&j->lock);
    tool_result_free(res);
    job_release(e);
    job_put(j);
    return NULL;
}

tooljob_t *tooljob_new(const char *root, tool_job_run_t run, void *ctx)
{
    tooljob_t *j;

    if (!run)
        return NULL;
    j = AIRY_CALLOC(1, sizeof(*j));
    if (!j)
        return NULL;
    if (airy_mtx_init(&j->lock) != 0) {
        AIRY_FREE(j);
        return NULL;
    }
    snprintf(j->root, sizeof(j->root), "%s", (root && root[0]) ? root : tooljob_root());
    j->run = run;
    j->ctx = ctx;
    j->refs = 1;
    job_load(j);
    return j;
}

void tooljob_free(tooljob_t *jobs)
{
    if (!jobs)
        return;
    airy_mtx_lock(&jobs->lock);
    jobs->stopping = 1;
    airy_mtx_unlock(&jobs->lock);
    job_put(jobs);
}

/* 取空闲槽位并初始化公共字段（jobs 回指 + 任务号）；返回时持锁，
 * 未取到则已解锁。submit/record 共用同一「淘汰-重取」序列。 */
static struct job_entry *job_alloc(tooljob_t *jobs)
{
    airy_mtx_lock(&jobs->lock);
    struct job_entry *e = job_slot(jobs);
    if (!e && job_evict(jobs) == 0)
        e = job_slot(jobs);
    if (!e) {
        airy_mtx_unlock(&jobs->lock);
        return NULL;
    }
    e->jobs = jobs;
    job_id_make(jobs, e->info.id, sizeof(e->info.id));
    return e;
}

int tooljob_submit(tooljob_t *jobs, const tool_execute_request_t *req, int timeout_sec,
                   char *job_id_out, size_t cap)
{
    struct job_entry *e;

    if (!jobs || !req || !req->tool_id || !job_id_out || cap < 8)
        return AIRY_ERR_INVALID_PARAM;
    airy_mtx_lock(&jobs->lock);
    int stopping = jobs->stopping;
    airy_mtx_unlock(&jobs->lock);
    if (stopping)
        return AIRY_ERR_SVC_STOPPED;
    e = job_alloc(jobs);
    if (!e)
        return AIRY_ERR_BUSY;
    snprintf(e->info.tool_id, sizeof(e->info.tool_id), "%s", req->tool_id);
    /* 两分账：principal 只给执行（ACL/审批），agent_id 位留给审计主体。 */
    e->principal = job_dup(req->agent_id);
    if (req->audit_id && req->audit_id[0])
        snprintf(e->info.agent_id, sizeof(e->info.agent_id), "%s", req->audit_id);
    else if (req->agent_id)
        snprintf(e->info.agent_id, sizeof(e->info.agent_id), "%s", req->agent_id);
    e->info.state = TOOL_JOB_RUNNING;
    e->info.created_ms = airy_time_wall_ms();
    e->info.timeout_sec = tooljob_clamp(timeout_sec);
    e->params = job_dup(req->params_json ? req->params_json : "{}");
    e->allow_dangerous = req->allow_dangerous;
    /* D-9 提交即留痕：脱敏参数与风险判定先落盘，执行中断也可追溯。 */
    e->info.risk = (int)tool_audit_risk(req->tool_id, e->params, e->info.risk_reason,
                                        sizeof(e->info.risk_reason));
    tool_audit_mask(e->params, e->info.params_sum, sizeof(e->info.params_sum));
    snprintf(e->info.approval, sizeof(e->info.approval), "%s",
             req->allow_dangerous ? "allow_dangerous" : "none");
    snprintf(e->info.sandbox, sizeof(e->info.sandbox), "%s", tool_audit_sbox());
    jobs->count++;
    jobs->refs++;
    atomic_fetch_add(&e->refs, 1);
    snprintf(job_id_out, cap, "%s", e->info.id);
    job_save(jobs, &e->info);
    airy_mtx_unlock(&jobs->lock);

    if (airy_platform_thread_create(&e->thread, job_worker, e) != 0) {
        char path[TOOL_JOB_ROOT_MAX + TOOL_JOB_ID_MAX + 16];

        airy_mtx_lock(&jobs->lock);
        job_path(jobs, e->info.id, path, sizeof(path));
        for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
            if (jobs->slots[i] == e) {
                jobs->slots[i] = NULL;
                break;
            }
        }
        jobs->count--;
        jobs->refs--;
        atomic_fetch_sub(&e->refs, 1);
        airy_mtx_unlock(&jobs->lock);
        job_release(e);
        airy_io_remove_file(path);
        return AIRY_ERR_SYS_THREAD;
    }
    airy_platform_thread_detach(e->thread);
    SVC_LOG_INFO("tool job %s submitted: tool=%s timeout=%ds", e->info.id,
                 e->info.tool_id, e->info.timeout_sec);
    return 0;
}

int tooljob_poll(tooljob_t *jobs, const char *job_id, tool_job_info_t *out)
{
    struct job_entry *e;

    if (!jobs || !job_id || !out)
        return AIRY_ERR_INVALID_PARAM;
    AIRY_MEMSET(out, 0, sizeof(*out));
    airy_mtx_lock(&jobs->lock);
    e = job_get(jobs, job_id);
    if (!e) {
        airy_mtx_unlock(&jobs->lock);
        return AIRY_ERR_NOT_FOUND;
    }
    *out = e->info;
    out->output = job_dup(e->info.output);
    out->error = job_dup(e->info.error);
    airy_mtx_unlock(&jobs->lock);
    return 0;
}

int tooljob_record(tooljob_t *jobs, const char *tool_id, const char *agent_id,
                   const char *params_json, const tool_result_t *res, uint64_t start_ms,
                   char *job_id_out, size_t cap)
{
    struct job_entry *e;
    tool_job_state_t state;
    int risk;

    if (!jobs || !tool_id || !res || !job_id_out || cap < 8)
        return AIRY_ERR_INVALID_PARAM;
    e = job_alloc(jobs);
    if (!e)
        return AIRY_ERR_BUSY;
    snprintf(e->info.tool_id, sizeof(e->info.tool_id), "%s", tool_id);
    if (agent_id)
        snprintf(e->info.agent_id, sizeof(e->info.agent_id), "%s", agent_id);
    e->info.created_ms = start_ms ? start_ms : airy_time_wall_ms();
    e->info.finished_ms = airy_time_wall_ms();
    e->info.err_code = res->err_code;
    e->info.exit_code = res->exit_code;
    e->info.output = job_dup(res->output);
    e->info.error = job_dup(res->error);
    e->info.state = job_state_for(res);
    e->params = job_dup(params_json ? params_json : "{}");
    e->info.risk = (int)tool_audit_risk(tool_id, e->params, e->info.risk_reason,
                                        sizeof(e->info.risk_reason));
    tool_audit_mask(e->params, e->info.params_sum, sizeof(e->info.params_sum));
    tool_audit_sum(res->output, e->info.output_sum, sizeof(e->info.output_sum));
    snprintf(e->info.approval, sizeof(e->info.approval), "%s",
             res->approval[0] ? res->approval : "none");
    snprintf(e->info.sandbox, sizeof(e->info.sandbox), "%s",
             res->sandbox[0] ? res->sandbox : tool_audit_sbox());
    jobs->count++;
    job_save(jobs, &e->info);
    snprintf(job_id_out, cap, "%s", e->info.id);
    /* 槽位可能在解锁后被淘汰，日志内容先拷出再解锁。 */
    state = e->info.state;
    risk = e->info.risk;
    airy_mtx_unlock(&jobs->lock);
    SVC_LOG_INFO("tool job %s recorded: state=%s tool=%s risk=%d", job_id_out,
                 tooljob_state(state), tool_id, risk);
    return 0;
}

int tooljob_cancel(tooljob_t *jobs, const char *job_id)
{
    struct job_entry *e;

    if (!jobs || !job_id)
        return AIRY_ERR_INVALID_PARAM;
    airy_mtx_lock(&jobs->lock);
    e = job_get(jobs, job_id);
    if (!e) {
        airy_mtx_unlock(&jobs->lock);
        return AIRY_ERR_NOT_FOUND;
    }
    if (e->info.state != TOOL_JOB_RUNNING || e->cancel) {
        airy_mtx_unlock(&jobs->lock);
        return AIRY_ERR_STATE_ERROR;
    }
    /* 先进入终结中态，等执行线程停止后再由 job_fill 落终态，避免槽位
     * 在 worker 仍持 entry/cancel_token 时被淘汰释放。 */
    e->cancel = 1;
    e->info.state = TOOL_JOB_CANCELLING;
    airy_cancel_token_cancel(&e->cancel_token);
    airy_mtx_unlock(&jobs->lock);
    SVC_LOG_INFO("tool job %s cancelled by client (execution terminated)", job_id);
    return 0;
}

int tooljob_count(const tooljob_t *jobs)
{
    return jobs ? jobs->count : 0;
}

cJSON *tooljob_list(tooljob_t *jobs, int limit)
{
    int idx[TOOL_JOB_SLOTS];
    int n = 0;
    cJSON *arr;

    if (!jobs || limit <= 0)
        return NULL;
    if (limit > TOOL_JOB_SLOTS)
        limit = TOOL_JOB_SLOTS;
    arr = cJSON_CreateArray();
    if (!arr)
        return NULL;

    airy_mtx_lock(&jobs->lock);
    for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
        if (jobs->slots[i])
            idx[n++] = i;
    }
    /* 按创建时间倒序（最新在前），槽位复用后索引序不可依赖。 */
    for (int i = 1; i < n; i++) {
        int cur = idx[i];
        int j = i - 1;
        while (j >= 0 && jobs->slots[idx[j]]->info.created_ms <
                            jobs->slots[cur]->info.created_ms) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = cur;
    }
    if (n > limit)
        n = limit;
    for (int i = 0; i < n; i++) {
        cJSON *obj = tooljob_json(&jobs->slots[idx[i]]->info);
        if (obj)
            cJSON_AddItemToArray(arr, obj);
    }
    airy_mtx_unlock(&jobs->lock);
    return arr;
}

int tooljob_drain(tooljob_t *jobs, int timeout_ms)
{
    int waited = 0;

    if (!jobs)
        return AIRY_ERR_INVALID_PARAM;
    for (;;) {
        int busy = 0;

        airy_mtx_lock(&jobs->lock);
        for (int i = 0; i < TOOL_JOB_SLOTS; i++) {
            if (jobs->slots[i] &&
                (jobs->slots[i]->info.state == TOOL_JOB_RUNNING ||
                 jobs->slots[i]->info.state == TOOL_JOB_CANCELLING))
                busy++;
        }
        airy_mtx_unlock(&jobs->lock);
        if (!busy)
            return 0;
        if (waited >= timeout_ms)
            return AIRY_ETIMEDOUT;
        airy_sleep_ms(20);
        waited += 20;
    }
}
