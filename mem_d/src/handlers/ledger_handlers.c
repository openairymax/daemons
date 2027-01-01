// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file ledger_handlers.c
 * @brief Context-ledger + prompt-compression RPC handlers.
 *
 * 上下文台账（mem.ledger_*，0.1.5）与提示词压缩（mem.compress，0.1.5）。
 * 依赖全局 g_ledger 实例（创建失败时降级为 no-op）。
 */

#include "ledger_handlers.h"
#include "core/mem_daemon_ctx.h"

#include "airy_memory.h"
#include "error.h"
#include "daemon_main.h"
#include "daemon_rpc_client.h"
#include "platform_paths.h"
#include "engine/ledger.h"
#include "engine/compress.h"

#include <string.h>

/* L3 摘要走 llm.complete 的同步等待上限（兜底层，不该拖垮压缩请求） */
#define MEM_L3_SUMMARY_TIMEOUT_MS 15000

/* ── internal helpers ────────────────────────────────────────────────── */

static int ledger_status_from_string(const char *s)
{
    if (strcmp(s, "active") == 0) return LEDGER_STATUS_ACTIVE;
    if (strcmp(s, "evicted") == 0) return LEDGER_STATUS_EVICTED;
    if (strcmp(s, "compressed") == 0) return LEDGER_STATUS_COMPRESSED;
    if (strcmp(s, "deduped") == 0) return LEDGER_STATUS_DEDUPED;
    return -1; /* 未知状态：调用方必须拒绝，防误把 ACTIVE 当目标 */
}

static int ledger_type_from_string(const char *s)
{
    if (strcmp(s, "tool_def") == 0) return LEDGER_ENTRY_TOOL_DEF;
    if (strcmp(s, "user") == 0) return LEDGER_ENTRY_USER;
    if (strcmp(s, "tool_result") == 0) return LEDGER_ENTRY_TOOL_RESULT;
    if (strcmp(s, "assistant") == 0) return LEDGER_ENTRY_ASSISTANT;
    if (strcmp(s, "compressed") == 0) return LEDGER_ENTRY_COMPRESSED;
    if (strcmp(s, "cache_hit") == 0) return LEDGER_ENTRY_CACHE_HIT;
    return LEDGER_ENTRY_SYSTEM;
}

/* ── mem.ledger_append ───────────────────────────────────────────────── */

void handle_ledger_append(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    cJSON *entries = cJSON_GetObjectItem(params, "entries");

    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session) && entries &&
                    cJSON_IsArray(entries),
                    client_fd, "ledger_append 需 session_id + entries[]", id);

    int n = cJSON_GetArraySize(entries);
    ledger_entry_in_t *in = AIRY_CALLOC(n > 0 ? (size_t)n : 1, sizeof(ledger_entry_in_t));
    if (!in) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "OOM", id);
        return;
    }
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_GetArrayItem(entries, i);
        cJSON *type = cJSON_GetObjectItem(e, "entry_type");
        cJSON *text = cJSON_GetObjectItem(e, "text");
        cJSON *token_in = cJSON_GetObjectItem(e, "token_in");
        cJSON *token_out = cJSON_GetObjectItem(e, "token_out");
        cJSON *source = cJSON_GetObjectItem(e, "source");
        cJSON *ref_id = cJSON_GetObjectItem(e, "ref_id");
        in[i].entry_type = type && cJSON_IsString(type)
                               ? ledger_type_from_string(type->valuestring)
                               : LEDGER_ENTRY_SYSTEM;
        in[i].text = text && cJSON_IsString(text) ? text->valuestring : NULL;
        in[i].token_in = token_in && cJSON_IsNumber(token_in) && token_in->valuedouble > 0
                             ? (size_t)token_in->valuedouble
                             : 0;
        in[i].token_out = token_out && cJSON_IsNumber(token_out) && token_out->valuedouble > 0
                              ? (size_t)token_out->valuedouble
                              : 0;
        in[i].source = source && cJSON_IsString(source) ? source->valuestring : NULL;
        in[i].ref_id = ref_id && cJSON_IsString(ref_id) ? ref_id->valuestring : NULL;
    }

    char *ledger_id = NULL;
    int ret = mem_ledger_append(g_ledger, session->valuestring, in, (size_t)n, &ledger_id);
    AIRY_FREE(in);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "ledger_append 失败", id);
        AIRY_FREE(ledger_id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "ledger_id", ledger_id ? ledger_id : "");
    cJSON_AddNumberToObject(result, "appended", (double)n);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    AIRY_FREE(ledger_id);
}

/* ── mem.ledger_window ───────────────────────────────────────────────── */

void handle_ledger_window(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session), client_fd,
                    "ledger_window 需 session_id", id);
    ledger_window_t win;
    int ret = mem_ledger_window(g_ledger, session->valuestring, &win);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "ledger_window 失败", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < win.count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "entry_id", win.entries[i].entry_id);
        cJSON_AddStringToObject(item, "session_id", win.entries[i].session_id ? win.entries[i].session_id : "");
        cJSON_AddNumberToObject(item, "created_at", (double)win.entries[i].created_at);
        cJSON_AddNumberToObject(item, "seq", (double)win.entries[i].seq);
        cJSON_AddNumberToObject(item, "entry_type", (double)win.entries[i].entry_type);
        cJSON_AddNumberToObject(item, "status", (double)win.entries[i].status);
        cJSON_AddNumberToObject(item, "token_in", (double)win.entries[i].token_in);
        cJSON_AddNumberToObject(item, "token_out", (double)win.entries[i].token_out);
        cJSON_AddStringToObject(item, "source", win.entries[i].source ? win.entries[i].source : "");
        cJSON_AddStringToObject(item, "ref_id", win.entries[i].ref_id ? win.entries[i].ref_id : "");
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(result, "entries", arr);
    cJSON_AddNumberToObject(result, "total_tokens", (double)win.total_tokens);
    cJSON_AddBoolToObject(result, "warn", win.warn ? 1 : 0);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    mem_ledger_window_free(&win);
}

/* ── mem.ledger_budget ───────────────────────────────────────────────── */

void handle_ledger_budget(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session), client_fd,
                    "ledger_budget 需 session_id", id);
    size_t used = 0, limit = 0, headroom = 0;
    mem_ledger_budget(g_ledger, session->valuestring, &used, &limit, &headroom);
    cJSON *result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "used", (double)used);
    cJSON_AddNumberToObject(result, "limit", (double)limit);
    cJSON_AddNumberToObject(result, "headroom", (double)headroom);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* ── mem.ledger_mark ─────────────────────────────────────────────────── */

void handle_ledger_mark(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    cJSON *entry_ids = cJSON_GetObjectItem(params, "entry_ids");
    cJSON *status = cJSON_GetObjectItem(params, "status");
    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session) && entry_ids &&
                    cJSON_IsArray(entry_ids) && status && cJSON_IsString(status),
                    client_fd, "ledger_mark 需 session_id + entry_ids[] + status", id);
    int n = cJSON_GetArraySize(entry_ids);
    const char **ids = AIRY_CALLOC(n > 0 ? (size_t)n : 1, sizeof(char *));
    if (!ids) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "OOM", id);
        return;
    }
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_GetArrayItem(entry_ids, i);
        ids[i] = cJSON_IsString(e) ? e->valuestring : "";
    }
    size_t updated = 0;
    int st = ledger_status_from_string(status->valuestring);
    if (st < 0) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INVALID_PARAMS,
                           "ledger_mark 的 status 非法（active|evicted|compressed|deduped）", id);
        AIRY_FREE(ids);
        return;
    }
    int ret = mem_ledger_mark(g_ledger, session->valuestring, ids, (size_t)n, st, &updated);
    AIRY_FREE(ids);
    if (ret != AIRY_SUCCESS && ret != AIRY_ERR_NOT_FOUND) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "ledger_mark 失败", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddNumberToObject(result, "updated", (double)updated);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* ── mem.ledger_history ──────────────────────────────────────────────── */

void handle_ledger_history(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    cJSON *limit = cJSON_GetObjectItem(params, "limit");
    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session), client_fd,
                    "ledger_history 需 session_id", id);
    ledger_entry_view_t *items = NULL;
    size_t count = 0;
    size_t lim = limit && cJSON_IsNumber(limit) ? clamp_u32(limit->valueint, 0, 10000) : 0;
    int ret = mem_ledger_history(g_ledger, session->valuestring, lim, &items, &count);
    if (ret != AIRY_SUCCESS) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "ledger_history 失败", id);
        return;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON *events = cJSON_CreateArray();
    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "entry_id", items[i].entry_id);
        cJSON_AddNumberToObject(item, "seq", (double)items[i].seq);
        cJSON_AddNumberToObject(item, "entry_type", (double)items[i].entry_type);
        cJSON_AddNumberToObject(item, "token_in", (double)items[i].token_in);
        cJSON_AddNumberToObject(item, "token_out", (double)items[i].token_out);
        cJSON_AddNumberToObject(item, "status", (double)items[i].status);
        cJSON_AddStringToObject(item, "source", items[i].source ? items[i].source : "");
        cJSON_AddStringToObject(item, "ref_id", items[i].ref_id ? items[i].ref_id : "");
        cJSON_AddStringToObject(item, "supersedes", items[i].supersedes);
        cJSON_AddItemToArray(events, item);
    }
    cJSON_AddItemToObject(result, "events", events);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    mem_ledger_history_free(items, count);
}

/* ── mem.ledger_stats ────────────────────────────────────────────────── */

/* 台账统计口径唯一来源：mem.ledger_stats 与 mem.get_stats 均由此构造。 */
cJSON *mem_ledger_stats_json(void)
{
    if (!g_ledger)
        return NULL;
    mem_ledger_stats_t st;
    mem_ledger_stats(g_ledger, &st);
    cJSON *result = cJSON_CreateObject();
    if (!result)
        return NULL;
    cJSON_AddNumberToObject(result, "sessions", (double)st.sessions);
    cJSON_AddNumberToObject(result, "entries", (double)st.entries);
    cJSON_AddNumberToObject(result, "total_tokens", (double)st.total_tokens);
    return result;
}

void handle_ledger_stats(int id, airy_sock_t client_fd)
{
    cJSON *result = mem_ledger_stats_json();
    if (!result) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "ledger 未初始化", id);
        return;
    }
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
}

/* ── L3 摘要器（compress_summarize_fn） ──────────────────────────────── */

/* 14-prompt-compression.md 方案 C：调 llm.complete（本地快模型）对历史
 * 窗口生成结构化摘要（保留任务目标/关键约束/已得出结论/未解决问题）。
 * 失败一律返回 NULL → compress 层跳过 L3，兜底层不阻断压缩主路径。
 * 返回值须为 AIRY 分配内存（compress 层以 AIRY_FREE 释放）。 */
static char *mem_llm_summarize(const char *text, void *user_data)
{
    cJSON *params, *msgs, *msg;
    char *body = NULL, *resp_json = NULL, *out = NULL;
    cJSON *root = NULL, *choices, *choice, *content;
    int rc = AIRY_SUCCESS;
    const char *stage = "input";
    const char *session_id = (const char *)user_data;

    /* 失败路径此前一律静默 NULL，L3 降级无从观测；逐点告警并区分阶段。 */
    if (!text || !text[0]) {
        SVC_LOG_WARN("compress l3: empty summary input (session=%s)",
                     session_id ? session_id : "unknown");
        return NULL;
    }

    stage = "build-params";
    params = cJSON_CreateObject();
    msgs = params ? cJSON_AddArrayToObject(params, "messages") : NULL;
    if (!params || !msgs)
        goto done;
    msg = cJSON_CreateObject();
    if (!msg)
        goto done;
    cJSON_AddItemToArray(msgs, msg);
    cJSON_AddStringToObject(msg, "role", "system");
    cJSON_AddStringToObject(msg, "content",
                            "You are a context compression summarizer. Condense the "
                            "conversation history into a structured summary that preserves: "
                            "the task goal, key constraints, conclusions reached so far, and "
                            "open questions. Output only the summary.");
    msg = cJSON_CreateObject();
    if (!msg)
        goto done;
    cJSON_AddItemToArray(msgs, msg);
    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", text);
    cJSON_AddNumberToObject(params, "max_tokens", 512.0);

    stage = "serialize";
    body = cJSON_PrintUnformatted(params);
    if (!body)
        goto done;

    /* llm_d 监听 $AIRY_HOME/run/llm.sock（跨守护 RPC 统一入口） */
    stage = "llm.complete";
    rc = daemon_rpc_call(airy_runtime_dir_socket("llm.sock"), "complete", body, &resp_json,
                         MEM_L3_SUMMARY_TIMEOUT_MS);
    if (rc != AIRY_SUCCESS || !resp_json)
        goto done;
    stage = "parse-response";
    root = cJSON_Parse(resp_json);
    if (!root)
        goto done;
    choices = cJSON_GetObjectItem(root, "choices");
    choice = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    content = choice ? cJSON_GetObjectItem(choice, "content") : NULL;
    stage = "empty-summary";
    if (cJSON_IsString(content) && content->valuestring && content->valuestring[0])
        out = AIRY_STRDUP(content->valuestring);

done:
    if (out) {
        SVC_LOG_INFO("compress l3: summary ok (session=%s len=%zu)",
                     session_id ? session_id : "unknown", strlen(out));
    } else {
        SVC_LOG_WARN("compress l3: summarize failed at %s (session=%s rc=%d)",
                     stage, session_id ? session_id : "unknown", rc);
    }
    cJSON_Delete(root);
    AIRY_FREE(resp_json);
    if (body)
        cJSON_free(body);
    cJSON_Delete(params);
    return out;
}

/* ── mem.compress ────────────────────────────────────────────────────── */

/* 提示词压缩（14-prompt-compression.md §3：L1 默认开；L2 默认关，
 * 须过 A/B 门禁再灰度）。策略值来自声明面（config "compress" 段 / 环境变量），
 * 默认 fail-closed。
 * 入参：{session_id, entries:[{entry_id, entry_type, text}], max_tool_tokens?,
 *        max_turns?, dedup?}
 * 返回：{context, saved_tokens, actions:[{entry_id, entry_type, action}], marked,
 *        gate:{grayscale, acr, ttft_ms, allowed}}
 * 联动：对压缩条目 ledger.mark(COMPRESSED)，追加 compressed 块条目（可回放）。 */
void handle_compress(cJSON *params, int id, airy_sock_t client_fd)
{
    cJSON *session = cJSON_GetObjectItem(params, "session_id");
    cJSON *entries = cJSON_GetObjectItem(params, "entries");

    JSONRPC_REQUIRE(g_ledger && session && cJSON_IsString(session) && entries &&
                    cJSON_IsArray(entries),
                    client_fd, "compress 需 session_id + entries[]", id);

    int n = cJSON_GetArraySize(entries);
    compress_entry_in_t *in = AIRY_CALLOC(n > 0 ? (size_t)n : 1, sizeof(compress_entry_in_t));
    if (!in) {
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "OOM", id);
        return;
    }
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_GetArrayItem(entries, i);
        cJSON *eid = cJSON_GetObjectItem(e, "entry_id");
        cJSON *etype = cJSON_GetObjectItem(e, "entry_type");
        cJSON *text = cJSON_GetObjectItem(e, "text");
        in[i].entry_id = eid && cJSON_IsString(eid) ? eid->valuestring : "";
        in[i].entry_type = etype && cJSON_IsString(etype)
                               ? ledger_type_from_string(etype->valuestring)
                               : LEDGER_ENTRY_SYSTEM;
        in[i].text = text && cJSON_IsString(text) ? text->valuestring : NULL;
        cJSON *tin = cJSON_GetObjectItem(e, "token_in");
        in[i].token_in = tin && cJSON_IsNumber(tin) && tin->valuedouble > 0
                             ? (size_t)tin->valuedouble
                             : 0;
    }

    char *ctx = NULL;
    size_t saved = 0;
    compress_plan_item_t *actions = NULL;
    size_t action_count = 0;
    /* 14-prompt-compression.md §5：max_tool_tokens / max_turns / dedup
     * 经 mem.compress 参数面声明；缺省或越界取默认 1024 / 20 / 开。 */
    size_t max_tool = COMPRESS_DEFAULT_MAX_TOOL_TOKENS;
    size_t max_turns = COMPRESS_DEFAULT_MAX_TURNS;
    int dedup = 1;
    cJSON *pmt = cJSON_GetObjectItem(params, "max_tool_tokens");
    if (cJSON_IsNumber(pmt) && pmt->valuedouble >= 1.0 && pmt->valuedouble <= 1000000.0)
        max_tool = (size_t)pmt->valuedouble;
    cJSON *pmu = cJSON_GetObjectItem(params, "max_turns");
    if (cJSON_IsNumber(pmu) && pmu->valuedouble >= 1.0 && pmu->valuedouble <= 1000.0)
        max_turns = (size_t)pmu->valuedouble;
    cJSON *pdd = cJSON_GetObjectItem(params, "dedup");
    if (cJSON_IsBool(pdd))
        dedup = cJSON_IsTrue(pdd) ? 1 : 0;

    /* B5：压缩策略从声明面注入（默认 fail-closed）；L3 另须摘要器就位 */
    compress_config_t cfg = {
        .max_tool_tokens = max_tool,
        .max_turns = max_turns,
        .l1_enabled = g_config.compress_l1_enabled,
        .l2_enabled = g_config.compress_l2_enabled,
        .dedup = dedup,
        .gate = {
            .grayscale_enabled = g_config.compress_gate_grayscale,
            .acr = g_config.compress_gate_acr,
            .ttft_ms = g_config.compress_gate_ttft_ms,
        },
        .l3_enabled = g_config.compress_l3_enabled,
        .summarize_fn = mem_llm_summarize,
        /* 摘要失败日志需要会话号；此前 user_data 恒 NULL，L3 降级无法归因 */
        .summarize_ud = session->valuestring,
    };
    int ret = mem_compress_plan(g_ledger, session->valuestring, in, (size_t)n, &cfg, &ctx, &saved,
                                &actions, &action_count);
    AIRY_FREE(in);
    if (ret != AIRY_SUCCESS) {
        SVC_LOG_WARN("compress failed: session=%s entries=%d rc=%d l3=%d",
                     session->valuestring, n, ret, g_config.compress_l3_enabled ? 1 : 0);
        JSONRPC_SEND_ERROR(client_fd, JSONRPC_INTERNAL_ERROR, "compress 失败", id);
        mem_compress_plan_free(ctx, actions, action_count);
        return;
    }

    /* 台账联动：按 action 映射状态（DROP→EVICTED / DEDUP→DEDUPED /
     * TRUNCATE|EXTRACT|SUMMARIZE→COMPRESSED）。仅当有实际状态迁移（marked>0）
     * 才追加压缩块：防重复压缩已标记条目时 budget 不降反升（每次叠加新块）。 */
    size_t marked = 0;
    if (action_count > 0) {
        for (size_t i = 0; i < action_count; i++) {
            int st = LEDGER_STATUS_COMPRESSED;
            if (actions[i].action == COMPRESS_ACTION_DROP)
                st = LEDGER_STATUS_EVICTED;
            else if (actions[i].action == COMPRESS_ACTION_DEDUP)
                st = LEDGER_STATUS_DEDUPED;
            const char *id = actions[i].entry_id; size_t got = 0;
            mem_ledger_mark(g_ledger, session->valuestring, &id, 1, st, &got); marked += got;
        }
        if (marked > 0 && ctx && ctx[0]) {
            ledger_entry_in_t block = {0};
            block.entry_type = LEDGER_ENTRY_COMPRESSED;
            block.text = ctx;
            block.source = "ledger";
            block.ref_id = actions[0].entry_id;
            mem_ledger_append(g_ledger, session->valuestring, &block, 1, NULL);
        }
    }

    /* 压缩执行结果埋点：mem_d 没有独立 metrics 采集器，压缩链路的可观测
     * 口径就是这条结构化日志（会话、条数、动作数、节省与标记量、L3 开关）。 */
    SVC_LOG_INFO("compress ok: session=%s entries=%d actions=%zu saved=%zu marked=%zu l3=%d",
                 session->valuestring, n, action_count, saved, marked,
                 g_config.compress_l3_enabled ? 1 : 0);

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "context", ctx ? ctx : "");
    cJSON_AddNumberToObject(result, "saved_tokens", (double)saved);
    cJSON_AddNumberToObject(result, "marked", (double)marked);
    cJSON *acts = cJSON_CreateArray();
    for (size_t i = 0; i < action_count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "entry_id", actions[i].entry_id);
        cJSON_AddNumberToObject(item, "entry_type", (double)actions[i].entry_type);
        cJSON_AddNumberToObject(item, "action", (double)actions[i].action);
        cJSON_AddItemToArray(acts, item);
    }
    cJSON_AddItemToObject(result, "actions", acts);
    /* 门禁快照：acr/ttft 为声明面注入的实测值（缺失为 -1，呈现"不可用"而非伪零） */
    cJSON *gate = cJSON_CreateObject();
    cJSON_AddBoolToObject(gate, "grayscale", cfg.gate.grayscale_enabled);
    cJSON_AddNumberToObject(gate, "acr", cfg.gate.acr);
    cJSON_AddNumberToObject(gate, "ttft_ms", cfg.gate.ttft_ms);
    cJSON_AddBoolToObject(gate, "allowed", mem_compress_gate_pass(&cfg.gate));
    cJSON_AddItemToObject(result, "gate", gate);
    JSONRPC_SEND_SUCCESS(client_fd, result, id);
    mem_compress_plan_free(ctx, actions, action_count);
}
