// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_ledger.c
 * @brief Agent run 上下文台账接线（记账 + 预算 + 压缩闭环）。
 * mem_d 不可达或任一 RPC 失败时静默降级，不阻断主对话。
 */

#include "agent_run_internal.h"

#include "airy_memory.h"
#include "airy_run_stream.h"
#include "daemon_rpc_client.h"
#include "platform.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <string.h>

#define LG_TIMEOUT_MS 5000
#define LG_PREFIX "[compressed context]\n"

static void usage_norm(const agent_usage_in_t *in, uint64_t *pin, uint64_t *pout,
                       uint64_t *total, const char **src)
{
    *total = in->total;
    *pin = in->prompt;
    *pout = in->completion;
    if (src)
        *src = AIRY_RS_USAGE_PROVIDER;
    if (*total == 0) {
        *pin = (uint64_t)(in->prompt_bytes / 4);
        *pout = (uint64_t)(in->text_bytes / 4);
        *total = *pin + *pout;
        if (src)
            *src = AIRY_RS_USAGE_ESTIMATE;
    } else if (*pin + *pout == 0) {
        *pin = *total;
    }
}

cJSON *agent_usage_obj(const agent_usage_in_t *in)
{
    uint64_t total, pin, pout;
    const char *src;
    usage_norm(in, &pin, &pout, &total, &src);
    cJSON *u = cJSON_CreateObject();
    if (!u)
        return NULL;
    cJSON_AddNumberToObject(u, AIRY_RS_K_USAGE_PROMPT, (double)pin);
    cJSON_AddNumberToObject(u, AIRY_RS_K_USAGE_COMP, (double)pout);
    cJSON_AddNumberToObject(u, AIRY_RS_K_USAGE_TOTAL, (double)total);
    cJSON_AddNumberToObject(u, AIRY_RS_K_USAGE_COST, in->cost);
    cJSON_AddStringToObject(u, AIRY_RS_K_USAGE_SRC, src);
    return u;
}

cJSON *agent_tok_obj(const agent_usage_in_t *in)
{
    if (!in)
        return NULL;
    uint64_t total, pin, pout;
    usage_norm(in, &pin, &pout, &total, NULL);
    cJSON *t = cJSON_CreateObject();
    if (!t)
        return NULL;
    cJSON_AddNumberToObject(t, "input", (double)pin);
    cJSON_AddNumberToObject(t, "output", (double)pout);
    cJSON_AddNumberToObject(t, "total", (double)total);
    return t;
}

int agent_ledger_init(agent_ledger_t *lg, const char *sess)
{
    AIRY_MEMSET(lg, 0, sizeof(*lg));
    if (!sess || !sess[0] || strlen(sess) >= sizeof(lg->sess))
        return 0;
    AIRY_STRNCPY_TERM(lg->sess, sess, sizeof(lg->sess));
    snprintf(lg->sock, sizeof(lg->sock), "%s", airy_runtime_dir_socket("mem.sock"));
    if (!lg->sock[0])
        return 0;
    lg->enabled = 1;
    return 0;
}

void agent_ledger_free(agent_ledger_t *lg)
{
    if (lg->items)
        AIRY_FREE(lg->items);
    lg->items = NULL;
    lg->count = lg->cap = 0;
}

static char *lg_call(const agent_ledger_t *lg, const char *method, cJSON *params)
{
    char *params_str = cJSON_PrintUnformatted(params);
    if (!params_str)
        return NULL;
    char *resp = NULL;
    int rc = daemon_rpc_call(lg->sock, method, params_str, &resp, LG_TIMEOUT_MS);
    AIRY_FREE(params_str);
    if (rc != AIRY_SUCCESS) {
        AIRY_FREE(resp);
        return NULL;
    }
    return resp;
}

static void lg_item_push(agent_ledger_t *lg, const char *entry_id, const char *type, cJSON *msg)
{
    if (lg->count == lg->cap) {
        size_t ncap = lg->cap ? lg->cap * 2 : 8;
        agent_ledger_item_t *ni =
            (agent_ledger_item_t *)AIRY_REALLOC(lg->items, ncap * sizeof(agent_ledger_item_t));
        if (!ni)
            return;
        lg->items = ni;
        lg->cap = ncap;
    }
    agent_ledger_item_t *it = &lg->items[lg->count++];
    AIRY_STRNCPY_TERM(it->entry_id, entry_id, sizeof(it->entry_id));
    AIRY_STRNCPY_TERM(it->type, type, sizeof(it->type));
    it->msg = msg;
}

void agent_ledger_add(agent_ledger_t *lg, const char *type, const char *text, size_t token_out,
                      cJSON *msg)
{
    if (!lg->enabled || !type || !msg)
        return;
    cJSON *params = cJSON_CreateObject();
    cJSON *entries = cJSON_CreateArray();
    cJSON *e = cJSON_CreateObject();
    if (!params || !entries || !e) {
        cJSON_Delete(params);
        cJSON_Delete(entries);
        cJSON_Delete(e);
        return;
    }
    cJSON_AddStringToObject(params, "session_id", lg->sess);
    cJSON_AddStringToObject(e, "entry_type", type);
    if (text)
        cJSON_AddStringToObject(e, "text", text);
    if (token_out > 0)
        cJSON_AddNumberToObject(e, "token_out", (double)token_out);
    cJSON_AddStringToObject(e, "source", "agent");
    cJSON_AddItemToArray(entries, e);
    cJSON_AddItemToObject(params, "entries", entries);

    char *resp = lg_call(lg, "ledger_append", params);
    cJSON_Delete(params);
    if (!resp) {
        SVC_LOG_DEBUG("agent.run: ledger_append failed (session=%s)", lg->sess);
        return;
    }
    cJSON *root = cJSON_Parse(resp);
    AIRY_FREE(resp);
    cJSON *lid = root ? cJSON_GetObjectItem(root, "ledger_id") : NULL;
    lg_item_push(lg, cJSON_IsString(lid) ? lid->valuestring : "", type, msg);
    cJSON_Delete(root);
}

/* 候选起点为最后 assistant 映射项；无 assistant 时返回 count（无候选）。 */
static size_t lg_protect_start(const agent_ledger_t *lg)
{
    for (size_t i = lg->count; i > 0; --i) {
        if (strcmp(lg->items[i - 1].type, "assistant") == 0)
            return i - 1;
    }
    return lg->count;
}

/* 压缩候选 [1, protect)：保留入口 user，跳过摘要占位与失联消息。 */
static cJSON *lg_cand_entries(const agent_ledger_t *lg, size_t protect)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
        return NULL;
    for (size_t i = 1; i < protect; ++i) {
        const agent_ledger_item_t *it = &lg->items[i];
        if (!it->entry_id[0] || !it->msg)
            continue;
        cJSON *content = cJSON_GetObjectItem(it->msg, "content");
        if (!cJSON_IsString(content))
            continue;
        cJSON *e = cJSON_CreateObject();
        if (!e)
            continue;
        cJSON_AddStringToObject(e, "entry_id", it->entry_id);
        cJSON_AddStringToObject(e, "entry_type", it->type);
        cJSON_AddStringToObject(e, "text", content->valuestring);
        cJSON_AddItemToArray(arr, e);
    }
    if (cJSON_GetArraySize(arr) == 0) {
        cJSON_Delete(arr);
        return NULL;
    }
    return arr;
}

/* 判断消息是否属于候选映射区 [1, protect)。 */
static int lg_is_candidate(const agent_ledger_t *lg, size_t protect, const cJSON *msg)
{
    for (size_t j = 1; j < protect; ++j) {
        if (lg->items[j].msg == msg)
            return 1;
    }
    return 0;
}

#ifdef AGENT_LEDGER_TEST
static int lg_oom_once;
static void *lg_alloc(size_t n)
{
    if (lg_oom_once) {
        lg_oom_once = 0;
        return NULL;
    }
    return AIRY_MALLOC(n);
}
#else
static void *lg_alloc(size_t n) { return AIRY_MALLOC(n); }
#endif

/* 删除候选消息并原位插入摘要；重建映射避免悬空 msg，n_entries 仅供日志。 */
static void lg_apply(agent_ledger_t *lg, cJSON *messages, size_t protect, const char *context,
                     int n_entries)
{
    cJSON *summary = cJSON_CreateObject();
    size_t text_len = strlen(LG_PREFIX) + strlen(context) + 1;
    char *body = (char *)AIRY_MALLOC(text_len);
    if (!summary || !body) {
        cJSON_Delete(summary);
        AIRY_FREE(body);
        return;
    }
    snprintf(body, text_len, "%s%s", LG_PREFIX, context);
    cJSON_AddStringToObject(summary, "role", "user");
    cJSON_AddStringToObject(summary, "content", body);
    AIRY_FREE(body);

    if (protect > lg->count)
        protect = lg->count;
    int min_idx = -1;
    int msize = cJSON_GetArraySize(messages);
    for (int i = 0; i < msize; ++i) {
        if (lg_is_candidate(lg, protect, cJSON_GetArrayItem(messages, i))) {
            min_idx = i;
            break;
        }
    }
    if (min_idx < 0) {
        cJSON_Delete(summary);
        return;
    }
    size_t keep = 1 + (lg->count - protect);
    agent_ledger_item_t *ni = (agent_ledger_item_t *)lg_alloc((keep + 1) * sizeof(*ni));
    if (!ni) {
        cJSON_Delete(summary);
        return; /* 失败不改消息与映射，保持原快照一致 */
    }
    ni[0] = lg->items[0];
    size_t w = 1;
    for (size_t j = protect; j < lg->count; ++j)
        ni[w++] = lg->items[j];

    for (int i = msize - 1; i >= 0; --i) {
        if (lg_is_candidate(lg, protect, cJSON_GetArrayItem(messages, i)))
            cJSON_DeleteItemFromArray(messages, i);
    }
    cJSON *inserted =
        cJSON_InsertItemInArray(messages, min_idx, summary) ? summary : NULL;
    if (!inserted)
        cJSON_Delete(summary);

    AIRY_FREE(lg->items);
    lg->items = ni;
    lg->cap = keep + 1;
    lg->count = w;
    lg_item_push(lg, "", "user", inserted);
    SVC_LOG_INFO("agent.run: context compressed (session=%s, entries=%d, at=%d)", lg->sess,
                 n_entries, min_idx);
}

/* 取 ledger_window 裁决：返回非 NULL root 表示需要压缩（调用方负责释放）。 */
static cJSON *lg_window_ok(agent_ledger_t *lg)
{
    cJSON *params = cJSON_CreateObject();
    if (!params)
        return NULL;
    cJSON_AddStringToObject(params, "session_id", lg->sess);
    char *resp = lg_call(lg, "ledger_window", params);
    cJSON_Delete(params);
    if (!resp) {
        SVC_LOG_DEBUG("agent.run: ledger_window failed (session=%s)", lg->sess);
        return NULL;
    }
    cJSON *root = cJSON_Parse(resp);
    AIRY_FREE(resp);
    cJSON *warn = root ? cJSON_GetObjectItem(root, "warn") : NULL;
    if (!root || !cJSON_IsTrue(warn)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

/* 取压缩候选并调用 compress，成功则本地替换。 */
static void lg_compress(agent_ledger_t *lg, cJSON *messages, size_t protect)
{
    cJSON *entries = protect > 1 ? lg_cand_entries(lg, protect) : NULL;
    if (!entries)
        return;
    cJSON *cparams = cJSON_CreateObject();
    if (!cparams) {
        cJSON_Delete(entries);
        return;
    }
    cJSON_AddStringToObject(cparams, "session_id", lg->sess);
    cJSON_AddItemToObject(cparams, "entries", entries);
    int n_entries = cJSON_GetArraySize(entries);
    char *comp_resp = lg_call(lg, "compress", cparams);
    cJSON_Delete(cparams); /* entries 所有权已随 params 递归释放 */
    if (!comp_resp) {
        SVC_LOG_DEBUG("agent.run: mem.compress failed (session=%s)", lg->sess);
        return;
    }
    cJSON *comp = cJSON_Parse(comp_resp);
    AIRY_FREE(comp_resp);
    cJSON *context = comp ? cJSON_GetObjectItem(comp, "context") : NULL;
    if (cJSON_IsString(context) && context->valuestring && context->valuestring[0])
        lg_apply(lg, messages, protect, context->valuestring, n_entries);
    cJSON_Delete(comp);
}

void agent_ledger_fit(agent_ledger_t *lg, cJSON *messages)
{
    if (!lg->enabled || !messages)
        return;
    cJSON *root = lg_window_ok(lg);
    if (!root)
        return;
    size_t protect = lg_protect_start(lg);
    lg_compress(lg, messages, protect);
    cJSON_Delete(root);
}
