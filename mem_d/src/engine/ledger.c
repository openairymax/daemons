/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file ledger.c
 * @brief 上下文台账实现（见 ledger.h）。
 *
 * 结构：会话链表 → 每条目 append-only 单向链。Token 计数复用
 * commons token_standard（airy_token_counter），C 侧单一权威。
 */

#include "ledger_internal.h"

#include "airy_memory.h"
#include "platform.h"
#include "token.h"
#include "token_standard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DEFAULT_BUDGET 32768UL
#define DEFAULT_WARN_RATIO 0.8
#define DEFAULT_MAX_SESSIONS 1024UL   /* 会话数上限：防 session 洪水 DoS */
#define DEFAULT_MAX_ENTRIES 200000UL  /* 全局条目上限：防台账无限增长 DoS */

/* ─── 工具 ─────────────────────────────────────────────────────────────── */

void entry_id_gen(mem_ledger_t *ledger, char out[LEDGER_ENTRY_ID_HEX + 1])
{
    uint64_t now = airy_time_ns();
    uint64_t r = (uint64_t)rand() ^ (uint64_t)(uintptr_t)ledger;
    snprintf(out, LEDGER_ENTRY_ID_HEX + 1, "%08x%08x%08x%08x",
             (uint32_t)(now & 0xFFFFFFFFUL), (uint32_t)((now >> 32) & 0xFFFFFFFFUL),
             (uint32_t)(r & 0xFFFFFFFFUL), (uint32_t)((unsigned long)++ledger->seq & 0xFFFFFFFFUL));
}

ledger_session_t *session_find(mem_ledger_t *ledger, const char *session_id)
{
    for (ledger_session_t *s = ledger->sessions; s; s = s->next) {
        if (strcmp(s->session_id, session_id) == 0)
            return s;
    }
    return NULL;
}

/* 原条目有效状态由最新 supersedes 状态记录决定，不修改原条目。 */
static int entry_status(const ledger_session_t *s, const ledger_entry_t *e)
{
    int st = e->status;
    if (e->supersedes[0])
        return st;
    for (const ledger_entry_t *r = s->head; r; r = r->next) {
        if (r->supersedes[0] && strcmp(r->supersedes, e->entry_id) == 0)
            st = r->status;
    }
    return st;
}

/* 计算 active 条目 token 合计（预算依据：有效状态 == ACTIVE） */
static void session_recalc_active(ledger_session_t *s)
{
    size_t total = 0;
    for (ledger_entry_t *e = s->head; e; e = e->next) {
        if (!e->supersedes[0] && entry_status(s, e) == LEDGER_STATUS_ACTIVE)
            total += e->token_in;
    }
    s->active_tokens = total;
}

static ledger_entry_t *entry_find_by_id(ledger_session_t *s, const char *entry_id)
{
    for (ledger_entry_t *e = s->head; e; e = e->next) {
        if (!e->supersedes[0] && strcmp(e->entry_id, entry_id) == 0)
            return e;
    }
    return NULL;
}

static ledger_entry_view_t *view_from_entry(const ledger_session_t *s, const ledger_entry_t *e)
{
    ledger_entry_view_t *v = AIRY_CALLOC(1, sizeof(ledger_entry_view_t));
    if (!v)
        return NULL;
    v->seq = e->seq;
    AIRY_STRNCPY_TERM(v->entry_id, e->entry_id, LEDGER_ENTRY_ID_HEX + 1);
    v->session_id = AIRY_STRDUP(e->session_id);
    v->entry_type = e->entry_type;
    v->token_in = e->token_in;
    v->token_out = e->token_out;
    v->source = e->source ? AIRY_STRDUP(e->source) : NULL;
    v->status = entry_status(s, e);
    v->created_at = e->created_at;
    v->ref_id = e->ref_id ? AIRY_STRDUP(e->ref_id) : NULL;
    AIRY_STRNCPY_TERM(v->supersedes, e->supersedes, sizeof(v->supersedes));
    return v;
}

/* ─── 生命周期 ─────────────────────────────────────────────────────────── */

mem_ledger_t *mem_ledger_create(size_t default_budget, double warn_ratio)
{
    mem_ledger_t *ledger = AIRY_CALLOC(1, sizeof(mem_ledger_t));
    if (!ledger)
        return NULL;
    ledger->default_budget = default_budget > 0 ? default_budget : DEFAULT_BUDGET;
    ledger->warn_ratio = warn_ratio > 0.0 && warn_ratio <= 1.0 ? warn_ratio : DEFAULT_WARN_RATIO;
    ledger->max_sessions = DEFAULT_MAX_SESSIONS;
    ledger->max_entries = DEFAULT_MAX_ENTRIES;
    AIRY_STRNCPY_TERM(ledger->token_family, AIRY_TOKEN_MODEL_NAME_DEFAULT,
                      sizeof(ledger->token_family));
    ledger->counter = airy_token_counter_create(ledger->token_family);
    if (!ledger->counter) {
        AIRY_FREE(ledger);
        return NULL;
    }
    return ledger;
}

int mem_ledger_set_tfam(mem_ledger_t *ledger, const char *family_name)
{
    if (!ledger)
        return AIRY_ERR_INVALID_PARAM;
    const char *name =
        (family_name && family_name[0]) ? family_name : AIRY_TOKEN_MODEL_NAME_DEFAULT;
    if (strcmp(name, ledger->token_family) == 0)
        return AIRY_SUCCESS;
    /* 先建后换：创建失败时保留原族，台账保持可用 */
    airy_token_counter_t *counter = airy_token_counter_create(name);
    if (!counter)
        return AIRY_ERR_OUT_OF_MEMORY;
    airy_token_counter_destroy(ledger->counter);
    ledger->counter = counter;
    AIRY_STRNCPY_TERM(ledger->token_family, name, sizeof(ledger->token_family));
    return AIRY_SUCCESS;
}

const char *mem_ledger_tfam(const mem_ledger_t *ledger)
{
    return ledger ? ledger->token_family : AIRY_TOKEN_MODEL_NAME_DEFAULT;
}

void mem_ledger_destroy(mem_ledger_t *ledger)
{
    if (!ledger)
        return;
    ledger_session_t *s = ledger->sessions;
    while (s) {
        ledger_session_t *ns = s->next;
        ledger_entry_t *e = s->head;
        while (e) {
            ledger_entry_t *ne = e->next;
            AIRY_FREE(e->session_id);
            AIRY_FREE(e->source);
            AIRY_FREE(e->ref_id);
            AIRY_FREE(e);
            e = ne;
        }
        AIRY_FREE(s->session_id);
        AIRY_FREE(s);
        s = ns;
    }
    if (ledger->counter)
        airy_token_counter_destroy(ledger->counter);
    AIRY_FREE(ledger);
}

int mem_ledger_window(mem_ledger_t *ledger, const char *session_id, ledger_window_t *out)
{
    ledger_session_t *s;
    ledger_entry_view_t *arr;
    size_t n = 0;

    if (!ledger || !session_id || !out)
        return AIRY_ERR_INVALID_PARAM;
    AIRY_MEMSET(out, 0, sizeof(*out));

    s = session_find(ledger, session_id);
    if (!s)
        return AIRY_SUCCESS; /* 会话不存在 → 空窗口 */

    arr = AIRY_CALLOC(s->entry_count ? s->entry_count : 1, sizeof(ledger_entry_view_t));
    if (!arr)
        return AIRY_ERR_OUT_OF_MEMORY;

    for (ledger_entry_t *e = s->head; e; e = e->next) {
        if (e->supersedes[0] || entry_status(s, e) != LEDGER_STATUS_ACTIVE)
            continue;
        ledger_entry_view_t *v = view_from_entry(s, e);
        if (!v)
            break;
        arr[n++] = *v;
        AIRY_FREE(v);
    }

    out->entries = arr;
    out->count = n;
    out->total_tokens = s->active_tokens;
    out->warn = s->active_tokens >= (size_t)((double)s->budget * ledger->warn_ratio);
    return AIRY_SUCCESS;
}

void mem_ledger_window_free(ledger_window_t *win)
{
    if (!win)
        return;
    for (size_t i = 0; i < win->count; i++) {
        AIRY_FREE(win->entries[i].session_id);
        AIRY_FREE(win->entries[i].source);
        AIRY_FREE(win->entries[i].ref_id);
    }
    AIRY_FREE(win->entries);
    win->entries = NULL;
    win->count = 0;
}

int mem_ledger_budget(mem_ledger_t *ledger, const char *session_id,
                      size_t *out_used, size_t *out_limit, size_t *out_headroom)
{
    ledger_session_t *s;

    if (!ledger || !session_id)
        return AIRY_ERR_INVALID_PARAM;
    s = session_find(ledger, session_id);
    if (!s) {
        if (out_used) *out_used = 0;
        if (out_limit) *out_limit = ledger->default_budget;
        if (out_headroom) *out_headroom = ledger->default_budget;
        return AIRY_SUCCESS;
    }
    if (out_used) *out_used = s->active_tokens;
    if (out_limit) *out_limit = s->budget;
    if (out_headroom) *out_headroom = s->active_tokens < s->budget ? s->budget - s->active_tokens : 0;
    return AIRY_SUCCESS;
}

int mem_ledger_mark(mem_ledger_t *ledger, const char *session_id,
                    const char **entry_ids, size_t count, int status, size_t *out_updated)
{
    ledger_session_t *s;
    size_t updated = 0;

    if (!ledger || !session_id || (!entry_ids && count > 0))
        return AIRY_ERR_INVALID_PARAM;
    /* 非法 status 拒绝：防止把 ACTIVE 条目错误"复活"/迁移到未知状态 */
    if (status < LEDGER_STATUS_ACTIVE || status > LEDGER_STATUS_DEDUPED)
        return AIRY_ERR_INVALID_PARAM;
    s = session_find(ledger, session_id);
    if (!s)
        return AIRY_ERR_NOT_FOUND;

    for (size_t i = 0; i < count; i++) {
        ledger_entry_t *e = entry_find_by_id(s, entry_ids[i]);
        if (!e)
            continue;
        if (entry_status(s, e) == status)
            continue; /* 幂等：同状态不重复记录（防重复压缩叠加块） */
        /* append-only：不修改原条目，追加一条 status 变更记录 */
        ledger_entry_t *rec = AIRY_CALLOC(1, sizeof(ledger_entry_t));
        if (!rec)
            return AIRY_ERR_OUT_OF_MEMORY;
        entry_id_gen(ledger, rec->entry_id);
        rec->session_id = AIRY_STRDUP(session_id);
        rec->source = AIRY_STRDUP("ledger");
        rec->ref_id = AIRY_STRDUP(e->entry_id); /* 指向被标记的原始条目 */
        if (!rec->session_id || !rec->source || !rec->ref_id) {
            AIRY_FREE(rec->session_id);
            AIRY_FREE(rec->source);
            AIRY_FREE(rec->ref_id);
            AIRY_FREE(rec);
            return AIRY_ERR_OUT_OF_MEMORY;
        }
        rec->entry_type = e->entry_type;
        rec->token_in = 0; /* 状态变更记录不占预算 */
        rec->token_out = 0;
        rec->status = status;
        rec->created_at = airy_time_ns();
        rec->seq = ++ledger->seq;
        AIRY_STRNCPY_TERM(rec->supersedes, e->entry_id, sizeof(rec->supersedes));

        if (s->tail)
            s->tail->next = rec;
        else
            s->head = rec;
        s->tail = rec;
        s->entry_count++;
        ledger->entry_count++;

        updated++;
    }

    session_recalc_active(s);
    if (out_updated)
        *out_updated = updated;
    return AIRY_SUCCESS;
}

int mem_ledger_history(mem_ledger_t *ledger, const char *session_id, size_t limit,
                       ledger_entry_view_t **out, size_t *out_count)
{
    ledger_session_t *s;
    size_t total = 0;

    if (!ledger || !session_id || !out || !out_count)
        return AIRY_ERR_INVALID_PARAM;
    *out = NULL;
    *out_count = 0;

    s = session_find(ledger, session_id);
    if (!s)
        return AIRY_SUCCESS;

    for (ledger_entry_t *e = s->head; e; e = e->next)
        total++;

    size_t take = limit > 0 && limit < total ? limit : total;
    if (take == 0)
        return AIRY_SUCCESS;

    ledger_entry_view_t *arr = AIRY_CALLOC(take, sizeof(ledger_entry_view_t));
    if (!arr)
        return AIRY_ERR_OUT_OF_MEMORY;

    /* 返回最近 take 条（旧 → 新，与链序一致） */
    size_t written = 0;
    ledger_entry_t *walk = s->head;
    /* 先定位到第 (total - take) 个 */
    for (size_t i = 0; i < total - take; i++)
        walk = walk->next;
    for (; walk; walk = walk->next) {
        ledger_entry_view_t *v = view_from_entry(s, walk);
        if (!v)
            break;
        arr[written++] = *v;
        AIRY_FREE(v);
    }

    *out = arr;
    *out_count = written;
    return AIRY_SUCCESS;
}

void mem_ledger_history_free(ledger_entry_view_t *items, size_t count)
{
    if (!items)
        return;
    for (size_t i = 0; i < count; i++) {
        AIRY_FREE(items[i].session_id);
        AIRY_FREE(items[i].source);
        AIRY_FREE(items[i].ref_id);
    }
    AIRY_FREE(items);
}

void mem_ledger_stats(mem_ledger_t *ledger, mem_ledger_stats_t *out)
{
    if (!ledger || !out)
        return;
    out->sessions = ledger->session_count;
    out->entries = ledger->entry_count;
    out->total_tokens = ledger->total_tokens;
}

double mem_ledger_warn_ratio(const mem_ledger_t *ledger)
{
    return ledger ? ledger->warn_ratio : DEFAULT_WARN_RATIO;
}
