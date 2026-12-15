/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file ledger_append.c
 * @brief 上下文台账 append-only 追加域：两阶段分配、批内回滚与链表挂接。
 */

#include "ledger_internal.h"

#include "airy_memory.h"
#include "platform.h"
#include "token.h"
#include "token_standard.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 批内失败回滚：释放已建 [0,n) 条目与批数组；新会话未入链则一并丢弃，
   保证 append 原子性（不残留空会话、不残留半批）。 */
static void append_rollback(ledger_session_t *s, ledger_entry_t **batch, size_t n)
{
    if (batch) {
        for (size_t j = 0; j < n; j++) {
            AIRY_FREE(batch[j]->session_id);
            AIRY_FREE(batch[j]->source);
            AIRY_FREE(batch[j]->ref_id);
            AIRY_FREE(batch[j]);
        }
        AIRY_FREE(batch);
    }
    if (!s->head) {
        AIRY_FREE(s->session_id);
        AIRY_FREE(s);
    }
}

/* 参数与容量前置校验：任何一项不满足即拒绝，不产生副作用。 */
static int append_args_ok(mem_ledger_t *ledger, const char *session_id,
                          const ledger_entry_in_t *entries, size_t count)
{
    size_t len;

    if (!ledger || !session_id || (!entries && count > 0))
        return AIRY_ERR_INVALID_PARAM;
    len = strlen(session_id);
    if (len == 0 || len > MAX_SESSION_ID_LEN)
        return AIRY_ERR_INVALID_PARAM;
    if (count == 0)
        return AIRY_SUCCESS;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].entry_type < LEDGER_ENTRY_SYSTEM ||
            entries[i].entry_type > LEDGER_ENTRY_CACHE_HIT)
            return AIRY_ERR_INVALID_PARAM;
    }
    if (ledger->entry_count + count > ledger->max_entries)
        return AIRY_ERR_OVERFLOW;
    return AIRY_SUCCESS;
}

/* 取会话；新会话只分配不入链，批内失败时由 append_rollback 一并释放。 */
static int append_session(mem_ledger_t *ledger, const char *session_id,
                          ledger_session_t **out)
{
    ledger_session_t *s = session_find(ledger, session_id);

    if (s) {
        *out = s;
        return AIRY_SUCCESS;
    }
    if (ledger->session_count >= ledger->max_sessions)
        return AIRY_ERR_OVERFLOW;
    s = AIRY_CALLOC(1, sizeof(ledger_session_t));
    if (!s)
        return AIRY_ERR_OUT_OF_MEMORY;
    s->session_id = AIRY_STRDUP(session_id);
    s->budget = ledger->default_budget;
    if (!s->session_id) {
        AIRY_FREE(s);
        return AIRY_ERR_OUT_OF_MEMORY;
    }
    *out = s;
    return AIRY_SUCCESS;
}

/* 两阶段之一：全部分配成功才返回；失败时已分配部分就地回滚（含新会话）。 */
static int append_fill(mem_ledger_t *ledger, ledger_session_t *s,
                       const char *session_id, const ledger_entry_in_t *entries,
                       size_t count, ledger_entry_t **batch, char *first_id)
{
    for (size_t i = 0; i < count; i++) {
        const ledger_entry_in_t *in = &entries[i];
        ledger_entry_t *e = AIRY_CALLOC(1, sizeof(ledger_entry_t));

        if (!e) {
            append_rollback(s, batch, i);
            return AIRY_ERR_OUT_OF_MEMORY;
        }
        entry_id_gen(ledger, e->entry_id);
        if (i == 0)
            AIRY_STRNCPY_TERM(first_id, e->entry_id, LEDGER_ENTRY_ID_HEX + 1);
        e->session_id = AIRY_STRDUP(session_id);
        if (!e->session_id) {
            AIRY_FREE(e);
            append_rollback(s, batch, i);
            return AIRY_ERR_OUT_OF_MEMORY;
        }
        e->entry_type = in->entry_type;
        e->token_in = in->token_in > 0
                          ? in->token_in
                          : (in->text ? airy_token_counter_count(ledger->counter, in->text) : 0);
        e->token_out = in->token_out;
        e->source = in->source ? AIRY_STRDUP(in->source) : NULL;
        e->status = LEDGER_STATUS_ACTIVE;
        e->created_at = airy_time_ns();
        e->ref_id = in->ref_id ? AIRY_STRDUP(in->ref_id) : NULL;
        e->seq = ++ledger->seq;
        batch[i] = e;
    }
    return AIRY_SUCCESS;
}

/* 两阶段之二：批全部就绪后一次链接，新会话此刻才入链。 */
static void append_link(mem_ledger_t *ledger, ledger_session_t *s,
                        ledger_entry_t **batch, size_t count)
{
    if (!s->head) {
        s->next = ledger->sessions;
        ledger->sessions = s;
        ledger->session_count++;
    }
    for (size_t i = 0; i < count; i++) {
        ledger_entry_t *e = batch[i];

        if (s->tail)
            s->tail->next = e;
        else
            s->head = e;
        s->tail = e;
        s->entry_count++;
        s->active_tokens += e->token_in;
        ledger->entry_count++;
        ledger->total_tokens += e->token_in;
    }
}

int mem_ledger_append(mem_ledger_t *ledger, const char *session_id,
                      const ledger_entry_in_t *entries, size_t count,
                      char **out_ledger_id)
{
    ledger_session_t *s = NULL;
    ledger_entry_t **batch;
    char first_id[LEDGER_ENTRY_ID_HEX + 1] = {0};
    int rc;

    if (out_ledger_id)
        *out_ledger_id = NULL;
    rc = append_args_ok(ledger, session_id, entries, count);
    if (rc != AIRY_SUCCESS)
        return rc;
    if (count == 0)
        return AIRY_SUCCESS;

    rc = append_session(ledger, session_id, &s);
    if (rc != AIRY_SUCCESS)
        return rc;

    batch = AIRY_MALLOC(sizeof(ledger_entry_t *) * count);
    if (!batch) {
        append_rollback(s, NULL, 0);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    /* append_fill 失败时连 batch 一并回滚，此处不得再释放 */
    rc = append_fill(ledger, s, session_id, entries, count, batch, first_id);
    if (rc != AIRY_SUCCESS)
        return rc;

    append_link(ledger, s, batch, count);
    AIRY_FREE(batch);

    if (out_ledger_id)
        *out_ledger_id = AIRY_STRDUP(first_id);
    return AIRY_SUCCESS;
}
