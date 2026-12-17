// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file agent_run_loop_catalog.c
 * @brief Agent run 循环工具目录协商域：目录快照采样、下发与撤销。
 *
 * 目录唯一来源是 tool_d 的 list_tools，同一快照既下发模型也用于派发校验；
 * 会话内证不可用的工具进入累积拒绝集并在撤销时触发重新采样。
 */

#include "agent_run_loop_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- C-16 工具目录协商 ----
 * 目录唯一来源是 tool_d 的 list_tools（含 available / denied_reason）：本
 * 模块每轮采样一次（≤1 次），同一份快照既用于下发 LLM，也用于派发校验，
 * 消除「下发一份、执行用另一份」。会话内被证明不可用（策略拒绝 / 无处理器）
 * 的工具进 cat_denied 并跨轮累积，重新采样时不再回到可见集。 */

int run_cat_has(const cJSON *tools, const char *name)
{
    const cJSON *it = NULL;
    if (!tools || !name || !name[0])
        return 0;
    cJSON_ArrayForEach(it, tools)
    {
        const char *n =
            cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(it, "function"), "name"));
        if (n && strcmp(n, name) == 0)
            return 1;
    }
    return 0;
}

/* 同名条目全部移除：重定义（tool_create 后重新采样）与撤销共用此出口。 */
static void run_cat_drop(cJSON *tools, const char *name)
{
    if (!tools || !name || !name[0])
        return;
    for (int i = cJSON_GetArraySize(tools) - 1; i >= 0; --i) {
        const char *n = cJSON_GetStringValue(
            cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(tools, i), "function"),
                                "name"));
        if (n && strcmp(n, name) == 0)
            cJSON_DeleteItemFromArray(tools, i);
    }
}

/* 追加一条 OpenAI tools 条目；schema 缺失时补合法空对象，避免模型侧
 * 因单个条目不合法而拒收整套工具。 */
static void run_cat_add(cJSON *tools, const char *name, const char *desc, const cJSON *schema)
{
    if (!tools || !name || !name[0])
        return;
    run_cat_drop(tools, name);
    cJSON *entry = cJSON_CreateObject();
    cJSON *fn = cJSON_CreateObject();
    if (!entry || !fn) {
        cJSON_Delete(entry);
        cJSON_Delete(fn);
        return;
    }
    cJSON_AddStringToObject(entry, "type", "function");
    cJSON_AddStringToObject(fn, "name", name);
    cJSON_AddStringToObject(fn, "description", desc ? desc : "");
    cJSON *params = cJSON_IsObject(schema) ? cJSON_Duplicate(schema, 1) : NULL;
    if (!params) {
        params = cJSON_CreateObject();
        if (params) {
            cJSON_AddStringToObject(params, "type", "object");
            cJSON_AddItemToObject(params, "properties", cJSON_CreateObject());
            cJSON_AddItemToObject(params, "required", cJSON_CreateArray());
        }
    }
    cJSON_AddItemToObject(fn, "parameters", params);
    cJSON_AddItemToObject(entry, "function", fn);
    cJSON_AddItemToArray(tools, entry);
}

static int cat_denied_has(const cJSON *denied, const char *name)
{
    const cJSON *it = NULL;
    if (!denied || !name || !name[0])
        return 0;
    cJSON_ArrayForEach(it, denied)
    {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_TOOL));
        if (n && strcmp(n, name) == 0)
            return 1;
    }
    return 0;
}

const char *cat_block(const cJSON *denied, const char *name)
{
    const cJSON *it = NULL;
    if (!denied || !name)
        return NULL;
    cJSON_ArrayForEach(it, denied)
    {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_TOOL));
        if (n && strcmp(n, name) == 0)
            return cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_DENIED_REASON));
    }
    return NULL;
}

/* 记录不可用原因：同一工具在会话内保留首个原因，不因后续调用改写。 */
static void run_cat_deny(cJSON *denied, const char *name, const char *reason)
{
    if (!denied || !name || !name[0] || cat_denied_has(denied, name))
        return;
    cJSON *e = cJSON_CreateObject();
    if (!e)
        return;
    cJSON_AddStringToObject(e, AIRY_RS_K_TOOL, name);
    cJSON_AddStringToObject(e, AIRY_RS_K_DENIED_REASON,
                            reason && reason[0] ? reason : AIRY_TOOL_DENIED_POLICY);
    cJSON_AddItemToArray(denied, e);
}

/* 目录快照事件：tools 是本轮真正下发给模型的工具名，available 是可用条数，
 * denied 逐条带原因。catalog_source 区分实时目录与静态 bootstrap。 */
static void run_cat_emit(loop_ctx_t *r)
{
    if (!r->catalog || !r->cat_src)
        return;
    cJSON *ev = cJSON_CreateObject();
    if (!ev)
        return;
    cJSON_AddStringToObject(ev, AIRY_RS_K_CATALOG_SOURCE, r->cat_src);
    cJSON *names = cJSON_CreateArray();
    int avail = 0;
    if (names) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, r->catalog)
        {
            const char *n = cJSON_GetStringValue(
                cJSON_GetObjectItem(cJSON_GetObjectItem(it, "function"), "name"));
            if (n) {
                cJSON_AddItemToArray(names, cJSON_CreateString(n));
                avail++;
            }
        }
        cJSON_AddItemToObject(ev, AIRY_RS_K_TOOLS, names);
    }
    cJSON_AddNumberToObject(ev, AIRY_RS_K_AVAILABLE, avail);
    cJSON *den = r->cat_denied ? cJSON_Duplicate(r->cat_denied, 1) : NULL;
    cJSON_AddItemToObject(ev, AIRY_RS_K_DENIED, den ? den : cJSON_CreateArray());
    run_ev_send(r, AIRY_RS_TYPE_CATALOG, ev);
}

/* 目录指纹：来源 + 可见集 + 不可用集。指纹不变说明目录没变，不重复推送。 */
static uint64_t run_cat_sig(const loop_ctx_t *r)
{
    uint64_t h = run_call_sig(r->cat_src ? r->cat_src : "", "");
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, r->catalog)
    {
        const char *n =
            cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(it, "function"), "name"));
        if (n)
            h = run_call_sig(n, "") ^ (h * 1099511628211ULL);
    }
    cJSON_ArrayForEach(it, r->cat_denied)
    {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_TOOL));
        const char *rs =
            cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_DENIED_REASON));
        if (n)
            h = run_call_sig(n, rs ? rs : "") ^ (h * 1099511628211ULL);
    }
    return h;
}

/* tool_d 不可达时的 bootstrap：静态 SSoT 只保证模型仍有工具可用，事件必须
 * 标 catalog_source=static（判据允许的唯一例外，且必须对客户端可见）。
 * 会话内已撤销的工具在 bootstrap 中同样剔除。 */
static void catalog_static(loop_ctx_t *r)
{
    cJSON *src = cJSON_Parse(AIRY_TOOLS_JSON_SOURCE);
    if (!src)
        return;
    for (int i = cJSON_GetArraySize(src) - 1; i >= 0; --i) {
        const char *n = cJSON_GetStringValue(
            cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(src, i), "function"), "name"));
        if (n && cat_denied_has(r->cat_denied, n))
            cJSON_DeleteItemFromArray(src, i);
    }
    cJSON_Delete(r->catalog);
    r->catalog = src;
    r->cat_src = AIRY_RS_CATALOG_SOURCE_STATIC;
}

/* 单条 list_tools 条目分流：不可用进 cat_denied，已证不可用跳过，其余入目录。 */
static void catalog_take(loop_ctx_t *r, const cJSON *it, cJSON *next)
{
    const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, "name"));
    if (!n || !n[0])
        n = cJSON_GetStringValue(cJSON_GetObjectItem(it, "id"));
    if (!n || !n[0])
        return;
    const cJSON *avail = cJSON_GetObjectItem(it, "available");
    if (cJSON_IsBool(avail) && !cJSON_IsTrue(avail)) {
        run_cat_deny(r->cat_denied, n,
                     cJSON_GetStringValue(cJSON_GetObjectItem(it, AIRY_RS_K_DENIED_REASON)));
        return;
    }
    if (cat_denied_has(r->cat_denied, n))
        return; /* 会话内已证不可用：不再回到可见集 */
    run_cat_add(next, n, cJSON_GetStringValue(cJSON_GetObjectItem(it, "description")),
                cJSON_GetObjectItem(it, "input_schema"));
}

/* 子任务委派能力注入（N-8）：只在本层仍可下探时出现在目录里。到顶后目录
 * 没有这项能力，模型不会再试着派活，也不需要靠报错教会它边界。 */
static void cat_inject_sub(loop_ctx_t *r)
{
    const cJSON *it = NULL;
    cJSON *schema = NULL;
    if (!r->catalog || sub_depth() >= sub_limits().max_depth)
        return;
    cJSON_ArrayForEach(it, r->catalog)
    {
        const char *n = cJSON_GetStringValue(
            cJSON_GetObjectItem(cJSON_GetObjectItem(it, "function"), "name"));
        if (n && strcmp(n, AGENT_SUB_TOOL) == 0)
            return;
    }
    schema = cJSON_Parse(sub_schema());
    if (!schema)
        return;
    run_cat_add(r->catalog, AGENT_SUB_TOOL, sub_desc(), schema);
    cJSON_Delete(schema);
}

/* 目录已换：摘要变化才推送快照事件。 */
static void catalog_publish(loop_ctx_t *r)
{
    cat_inject_sub(r);
    uint64_t sig = run_cat_sig(r);
    if (sig != r->cat_hash) {
        r->cat_hash = sig;
        run_cat_emit(r);
    }
}

/* 每轮唯一的一次目录采样：include_denied 一次取全，避免两次调用产生两份
 * 不一致快照；不可用条目在此分流进 cat_denied，绝不进 catalog。 */
void catalog_load(loop_ctx_t *r)
{
    if (!r->catalog || !r->cat_denied)
        return;
    char sock[AGENT_RUN_SOCK_BUF];
    snprintf(sock, sizeof(sock), "%s", airy_runtime_dir_socket("tool.sock"));
    char *resp = NULL;
    int rc = daemon_rpc_call(sock, "list_tools", "{\"include_denied\":true}", &resp,
                             AGENT_RUN_TOOL_TIMEOUT_MS);
    cJSON *root = NULL;
    if (rc == AIRY_SUCCESS && resp)
        root = cJSON_Parse(resp);
    AIRY_FREE(resp);
    cJSON *list = root ? (cJSON_IsArray(root) ? root : cJSON_GetObjectItem(root, "tools")) : NULL;
    if (!cJSON_IsArray(list)) {
        cJSON_Delete(root);
        catalog_static(r);
        catalog_publish(r);
        return;
    }

    cJSON *next = cJSON_CreateArray();
    if (!next) {
        cJSON_Delete(root);
        return;
    }
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, list)
    {
        catalog_take(r, it, next);
    }
    cJSON_Delete(root);

    cJSON_Delete(r->catalog);
    r->catalog = next;
    r->cat_src = AIRY_RS_CATALOG_SOURCE_LIVE;
    catalog_publish(r);
}

/* 工具自报策略拒绝 / 无处理器：立即移出本轮目录并记原因，下一轮重新采样
 * 时不再回到可见集。传输失败与业务错误（参数非法等）不撤销——那是调用
 * 问题，不是工具不可用。 */
void run_cat_revoke(loop_ctx_t *r, const char *name, int code)
{
    const char *reason = NULL;
    switch (code) {
    case AIRY_ERR_PERMISSION_DENIED:
    case AIRY_EPERM:
    case AIRY_EACCES:
        reason = AIRY_TOOL_DENIED_POLICY;
        break;
    case AIRY_ERR_NOT_SUPPORTED:
    case AIRY_ENOTSUP:
        reason = AIRY_TOOL_DENIED_HANDLER;
        break;
    default:
        return;
    }
    if (!name || !name[0])
        return;
    run_cat_deny(r->cat_denied, name, reason);
    run_cat_drop(r->catalog, name);
    r->cat_hash = 0; /* 目录已变：下一轮必须重新推送快照事件 */
}
