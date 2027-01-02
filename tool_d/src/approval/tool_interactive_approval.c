// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file tool_interactive_approval.c
 * @brief P0: tool-level interactive permission-approval implementation.
 */

#include "airy_memory.h"
#include "error.h"
#include "platform.h"
#include "svc_logger.h"
#include "sync.h"
#include "tool_interactive_approval.h"

#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>

#define AIRY_APPROVAL_DEFAULT_TIMEOUT_MS 120000u

#define ENV_APPROVAL_MODE "AIRY_TOOL_APPROVAL_MODE"
#define ENV_APPROVAL_TIMEOUT "AIRY_TOOL_APPROVAL_TIMEOUT_MS"
#define ENV_MODE_INTERACTIVE "interactive"

typedef struct interactive_pending_req {
    char *request_id;
    char *tool;
    char *agent_id;
    char *params;
    uint64_t created_at;
    airy_approval_outcome_t outcome;
    int resolved;
    struct interactive_pending_req *next;
} interactive_pending_req_t;

struct interactive_approval {
    bool enabled;
    uint64_t timeout_ms;
    sync_mutex_t lock;
    sync_condition_t cond;
    sync_condition_t drain;
    interactive_pending_req_t *head;
    uint64_t seq;
    int refs;
    int shutting;
};

static void pending_req_free(interactive_pending_req_t *req)
{
    if (!req)
        return;
    AIRY_FREE(req->request_id);
    AIRY_FREE(req->tool);
    AIRY_FREE(req->agent_id);
    AIRY_FREE(req->params);
    AIRY_FREE(req);
}

uint64_t approval_timeout_ms(void)
{
    const char *s = getenv(ENV_APPROVAL_TIMEOUT);
    if (s && s[0]) {
        long v = strtol(s, NULL, 10);
        if (v > 0)
            return (uint64_t)v;
    }
    return AIRY_APPROVAL_DEFAULT_TIMEOUT_MS;
}

interactive_approval_t *interactive_approval_create(void)
{
    interactive_approval_t *mgr =
        (interactive_approval_t *)AIRY_CALLOC(1, sizeof(interactive_approval_t));
    if (!mgr) {
        SVC_LOG_ERROR("interactive_approval_create: calloc failed");
        return NULL;
    }

    mgr->timeout_ms = approval_timeout_ms();

    const char *mode = getenv(ENV_APPROVAL_MODE);
    mgr->enabled = (mode && strcmp(mode, ENV_MODE_INTERACTIVE) == 0);

    mgr->seq = 0;
    mgr->head = NULL;

    if (sync_mutex_create(&mgr->lock, NULL) != SYNC_SUCCESS) {
        SVC_LOG_ERROR("interactive_approval_create: mutex create failed");
        AIRY_FREE(mgr);
        return NULL;
    }
    if (sync_condition_create(&mgr->cond, NULL) != SYNC_SUCCESS) {
        SVC_LOG_ERROR("interactive_approval_create: condition create failed");
        sync_mutex_free(mgr->lock);
        AIRY_FREE(mgr);
        return NULL;
    }
    if (sync_condition_create(&mgr->drain, NULL) != SYNC_SUCCESS) {
        sync_condition_free(mgr->cond);
        sync_mutex_free(mgr->lock);
        AIRY_FREE(mgr);
        return NULL;
    }
    mgr->refs = 1;

    SVC_LOG_INFO("P0: Interactive tool approval %s (timeout_ms=%llu)",
                 mgr->enabled ? "ENABLED" : "disabled", (unsigned long long)mgr->timeout_ms);
    return mgr;
}

static void approval_pending_deny_locked(interactive_approval_t *mgr)
{
    for (interactive_pending_req_t *p = mgr->head; p; p = p->next) {
        if (!p->resolved) {
            p->resolved = 1;
            p->outcome = AIRY_APPROVAL_DENIED;
        }
    }
}

int interactive_approval_cancel_all(interactive_approval_t *mgr)
{
    if (!mgr)
        return AIRY_ERR_INVALID_PARAM;
    sync_mutex_lock_ex(mgr->lock, NULL);
    approval_pending_deny_locked(mgr);
    sync_condition_broadcast_ex(mgr->cond);
    sync_mutex_unlock_ex(mgr->lock);
    return 0;
}

void interactive_approval_destroy(interactive_approval_t *mgr)
{
    if (!mgr)
        return;

    sync_mutex_lock_ex(mgr->lock, NULL);
    mgr->shutting = 1;
    approval_pending_deny_locked(mgr);
    sync_condition_broadcast_ex(mgr->cond);
    while (mgr->refs > 1) {
        sync_timeout_t to = {1000, false};
        if (sync_condition_wait_ex(mgr->drain, mgr->lock, &to) != SYNC_SUCCESS)
            continue;
    }
    /* All waiters unlinked their own request before dropping their ref. */
    interactive_pending_req_t *p = mgr->head;
    while (p) {
        interactive_pending_req_t *next = p->next;
        pending_req_free(p);
        p = next;
    }
    mgr->head = NULL;
    sync_mutex_unlock_ex(mgr->lock);

    sync_condition_free(mgr->drain);
    sync_condition_free(mgr->cond);
    sync_mutex_free(mgr->lock);
    AIRY_FREE(mgr);
}

bool interactive_approval_is_enabled(const interactive_approval_t *mgr)
{
    return (mgr != NULL) && mgr->enabled;
}

/* 持有 mgr->lock 时构造并入链请求；失败返回 NULL。request_id_hint 非空时
 * 直接采用（调用方预先亮出的凭据，裁决回帧经它对上本次执行，N-9）；
 * 冲突去重由调用方保证——先 probe 后提交的串行链上不会重号。 */
static interactive_pending_req_t *approval_new_locked(interactive_approval_t *mgr,
                                                          const char *tool, const char *agent_id,
                                                          const char *params_json,
                                                          const char *request_id_hint)
{
    interactive_pending_req_t *req =
        (interactive_pending_req_t *)AIRY_CALLOC(1, sizeof(interactive_pending_req_t));
    if (!req) {
        SVC_LOG_ERROR("interactive_approval_block: calloc failed");
        return NULL;
    }

    char reqbuf[72];
    uint64_t now = airy_time_wall_ms();
    if (request_id_hint && request_id_hint[0]) {
        req->request_id = AIRY_STRDUP(request_id_hint);
    } else {
        snprintf(reqbuf, sizeof(reqbuf), "req_%llu_%llu", (unsigned long long)now,
                 (unsigned long long)mgr->seq);
        req->request_id = AIRY_STRDUP(reqbuf);
    }
    req->tool = AIRY_STRDUP(tool);
    req->agent_id = AIRY_STRDUP(agent_id ? agent_id : "unknown");
    req->params = AIRY_STRDUP(params_json ? params_json : "");
    req->created_at = now;
    req->outcome = AIRY_APPROVAL_DENIED;
    req->resolved = 0;
    req->next = NULL;
    mgr->seq++;

    interactive_pending_req_t **pp = &mgr->head;
    while (*pp)
        pp = &(*pp)->next;
    *pp = req;

    SVC_LOG_INFO("P0: Interactive approval pending req=%s tool='%s' agent='%s'", req->request_id,
                 tool, agent_id ? agent_id : "?");
    return req;
}

/* 持有 mgr->lock 时等待决议至 deadline（超时即返回，由调用方置 detached）。 */
static void approval_wait_locked(interactive_approval_t *mgr, const interactive_pending_req_t *req,
                                 uint64_t deadline)
{
    while (!req->resolved && !mgr->shutting) {
        uint64_t now_ms = airy_time_ms();
        if (now_ms >= deadline)
            break;
        sync_timeout_t to = {deadline - now_ms, false};
        if (sync_condition_wait_ex(mgr->cond, mgr->lock, &to) != SYNC_SUCCESS)
            break;
    }
}

/* 持有 mgr->lock 时从 pending 链摘除 req。 */
static void approval_unlink(interactive_approval_t *mgr, interactive_pending_req_t *req)
{
    interactive_pending_req_t **q = &mgr->head;
    while (*q && *q != req)
        q = &(*q)->next;
    if (*q)
        *q = req->next;
}

char *interactive_approval_block(interactive_approval_t *mgr, const char *tool,
                                 const char *agent_id, const char *params_json,
                                 airy_approval_outcome_t *out_outcome)
{
    return appr_block_ext(mgr, tool, agent_id, params_json, NULL, out_outcome);
}

/* N-9：预指定凭据版。request_id_hint 非空时作为 pending 键，供调用方先把
 * 凭据亮给界面、再带着同一凭据提交真实执行。 */
char *appr_block_ext(interactive_approval_t *mgr, const char *tool,
                                     const char *agent_id, const char *params_json,
                                     const char *request_id_hint,
                                     airy_approval_outcome_t *out_outcome)
{
    if (!mgr || !tool || !out_outcome) {
        return NULL;
    }
    if (!mgr->enabled) {
        return NULL;
    }

    sync_mutex_lock_ex(mgr->lock, NULL);
    if (mgr->shutting) {
        sync_mutex_unlock_ex(mgr->lock);
        *out_outcome = AIRY_APPROVAL_DENIED;
        return NULL;
    }
    mgr->refs++;
    interactive_pending_req_t *req =
        approval_new_locked(mgr, tool, agent_id, params_json, request_id_hint);
    if (!req) {
        mgr->refs--;
        if (mgr->refs == 1)
            sync_condition_broadcast_ex(mgr->drain);
        sync_mutex_unlock_ex(mgr->lock);
        return NULL;
    }

    approval_wait_locked(mgr, req, airy_time_ms() + mgr->timeout_ms);
    approval_unlink(mgr, req);
    mgr->refs--;
    if (mgr->refs == 1)
        sync_condition_broadcast_ex(mgr->drain);
    sync_mutex_unlock_ex(mgr->lock);

    *out_outcome = req->outcome;
    char *request_id = AIRY_STRDUP(req->request_id);
    SVC_LOG_INFO("P0: Interactive approval resolved req=%s decision=%d", req->request_id,
                 (int)req->outcome);
    pending_req_free(req);
    return request_id;
}

int interactive_approval_resolve(interactive_approval_t *mgr, const char *request_id,
                                 const char *decision)
{
    if (!mgr || !request_id || !decision) {
        return AIRY_ERR_INVALID_PARAM;
    }

    airy_approval_outcome_t outcome;
    if (strcmp(decision, "allow") == 0) {
        outcome = AIRY_APPROVAL_ALLOWED;
    } else if (strcmp(decision, "always") == 0) {
        outcome = AIRY_APPROVAL_ALWAYS;
    } else if (strcmp(decision, "deny") == 0) {
        outcome = AIRY_APPROVAL_DENIED;
    } else {
        return AIRY_ERR_INVALID_PARAM;
    }

    sync_mutex_lock_ex(mgr->lock, NULL);
    interactive_pending_req_t *p = mgr->head;
    while (p) {
        if (strcmp(p->request_id, request_id) == 0) {
            if (p->resolved) {

                sync_mutex_unlock_ex(mgr->lock);
                return AIRY_ERR_STATE_ERROR;
            }
            p->resolved = 1;
            p->outcome = outcome;
            sync_mutex_unlock_ex(mgr->lock);
            sync_condition_broadcast_ex(mgr->cond);
            SVC_LOG_INFO("P0: Interactive approval decision req=%s decision=%s", request_id,
                         decision);
            return 0;
        }
        p = p->next;
    }
    sync_mutex_unlock_ex(mgr->lock);
    return AIRY_ERR_NOT_FOUND;
}

char *interactive_approval_pending_list_json(interactive_approval_t *mgr)
{
    if (!mgr) {
        return NULL;
    }
    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        return NULL;
    }

    sync_mutex_lock_ex(mgr->lock, NULL);
    interactive_pending_req_t *p = mgr->head;
    while (p) {
        cJSON *o = cJSON_CreateObject();
        if (o) {
            cJSON_AddStringToObject(o, "request_id", p->request_id);
            cJSON_AddStringToObject(o, "tool", p->tool);
            cJSON_AddStringToObject(o, "agent_id", p->agent_id);
            cJSON_AddStringToObject(o, "params", p->params);
            cJSON_AddNumberToObject(o, "created_at", (double)(uint64_t)p->created_at);
            cJSON_AddItemToArray(arr, o);
        }
        p = p->next;
    }
    sync_mutex_unlock_ex(mgr->lock);

    char *out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return out;
}
