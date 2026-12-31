// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file toolstream.c
 * @brief 流式响应装配唯一实现（B16-S3 c5/c6：收敛三份逐字同构副本至此）。
 */

#include "airy_prov/toolstream.h"
#include "airy_prov/provider_stream.h"
#include "airy_prov/provider_envelope.h"

#include "error.h"

#include <cjson_helpers.h>

#include <string.h>

static provider_tool_slot_t *tool_slot(provider_tool_acc_t *acc, int index)
{
    for (size_t k = 0; k < acc->count; k++) {
        if (acc->slot[k].index == index)
            return &acc->slot[k];
    }
    if (acc->count >= PROVIDER_TOOL_MAX)
        return NULL;
    provider_tool_slot_t *slot = &acc->slot[acc->count++];
    __builtin_memset(slot, 0, sizeof(*slot));
    slot->index = index;
    return slot;
}

static void tool_args_append(provider_tool_slot_t *slot, const char *frag)
{
    size_t flen = strlen(frag);
    if (flen == 0)
        return;
    size_t need = slot->args_len + flen + 1;
    if (need > slot->args_cap) {
        size_t cap = slot->args_cap ? slot->args_cap : 256;
        while (cap < need)
            cap *= 2;
        char *grown = (char *)AIRY_REALLOC(slot->args, cap);
        if (!grown)
            return;
        slot->args = grown;
        slot->args_cap = cap;
    }
    __builtin_memcpy(slot->args + slot->args_len, frag, flen);
    slot->args_len += flen;
    slot->args[slot->args_len] = '\0';
}

/* 定长字段首值锁定：仅当目标为空且来源非空时写入，超出容量截断。 */
static void tool_str_first(char *dst, size_t cap, const char *src)
{
    if (!src || !src[0] || dst[0])
        return;
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    __builtin_memcpy(dst, src, n);
    dst[n] = '\0';
}

provider_tool_slot_t *provider_tool_begin(provider_tool_acc_t *acc, int index, const char *id,
                                          const char *name)
{
    if (!acc)
        return NULL;
    provider_tool_slot_t *slot = tool_slot(acc, index);
    if (!slot)
        return NULL;
    tool_str_first(slot->id, sizeof(slot->id), id);
    tool_str_first(slot->name, sizeof(slot->name), name);
    return slot;
}

void provider_tool_args_add(provider_tool_acc_t *acc, int index, const char *frag)
{
    if (!acc || !frag)
        return;
    provider_tool_slot_t *slot = tool_slot(acc, index);
    if (slot)
        tool_args_append(slot, frag);
}

/* 槽位定位键：显式 index 是协议权威键。部分兼容端点（llama.cpp 服务端、
 * 部分中转网关）整条流不下发 index，只重复 id/name，或干脆只发 arguments
 * 分片。此时若以 acc->count 作新键，同一次调用会被切成 N 个碎片：name 只
 * 落首片，后续参数落进空名槽，流末装配出无 name 的 tool_call，执行侧必然
 * 「Tool not found」。故缺 index 时按 id 归并，无 id 则续写最后一个槽。 */
static int tool_slot_key(provider_tool_acc_t *acc, const cJSON *idxj, const char *id)
{
    if (cJSON_IsNumber(idxj))
        return (int)idxj->valuedouble;
    if (id && id[0]) {
        for (size_t k = 0; k < acc->count; k++) {
            if (acc->slot[k].id[0] && strcmp(acc->slot[k].id, id) == 0)
                return acc->slot[k].index;
        }
        int next = 0;
        for (size_t k = 0; k < acc->count; k++) {
            if (acc->slot[k].index >= next)
                next = acc->slot[k].index + 1;
        }
        return next;
    }
    return acc->count > 0 ? acc->slot[acc->count - 1].index : 0;
}

void provider_tool_delta(provider_tool_acc_t *acc, const cJSON *delta)
{
    cJSON *tcs = cJSON_GetObjectItem(delta, "tool_calls");
    if (!cJSON_IsArray(tcs))
        return;
    int tn = cJSON_GetArraySize(tcs);
    for (int ti = 0; ti < tn; ti++) {
        cJSON *tc = cJSON_GetArrayItem(tcs, ti);
        cJSON *idxj = cJSON_GetObjectItem(tc, "index");
        cJSON *idj = cJSON_GetObjectItem(tc, "id");
        cJSON *fn = cJSON_GetObjectItem(tc, "function");
        cJSON *namej = cJSON_IsObject(fn) ? cJSON_GetObjectItem(fn, "name") : NULL;
        cJSON *argj = cJSON_IsObject(fn) ? cJSON_GetObjectItem(fn, "arguments") : NULL;
        const char *id = (cJSON_IsString(idj) && idj->valuestring) ? idj->valuestring : NULL;
        const char *name =
            (cJSON_IsString(namej) && namej->valuestring) ? namej->valuestring : NULL;
        int idx = tool_slot_key(acc, idxj, id);
        if (!provider_tool_begin(acc, idx, id, name))
            continue;
        if (cJSON_IsString(argj) && argj->valuestring)
            provider_tool_args_add(acc, idx, argj->valuestring);
    }
}

char *provider_tool_json(const provider_tool_acc_t *acc)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
        return NULL;
    for (size_t i = 0; i < acc->count; i++) {
        const provider_tool_slot_t *slot = &acc->slot[i];
        /* 无名槽＝无主参数碎片：OpenAI 要求 tool_calls 元素必带
         * function.name，缺名条目回灌上游即 400、执行侧即 Tool not found，
         * 故装配期丢弃，不交付无效条目。 */
        if (!slot->name[0])
            continue;
        cJSON *tc = cJSON_CreateObject();
        cJSON *fn = cJSON_CreateObject();
        if (!tc || !fn) {
            if (tc)
                cJSON_Delete(tc);
            if (fn)
                cJSON_Delete(fn);
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddStringToObject(tc, "id", slot->id[0] ? slot->id : "call_unknown");
        /* 续轮必需：tool_calls 元素必须携带 "type":"function"，缺失时
         * 上游对 assistant tool_calls 严格校验并 400
         * （2026-08-16 探针确认：no-type 0B / with-type 200）。 */
        cJSON_AddStringToObject(tc, "type", "function");
        cJSON_AddStringToObject(fn, "name", slot->name);
        cJSON_AddStringToObject(fn, "arguments", slot->args ? slot->args : "");
        cJSON_AddItemToObject(tc, "function", fn);
        cJSON_AddItemToArray(arr, tc);
    }
    char *js = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return js;
}

int provider_tool_flush(provider_tool_acc_t *acc, llm_response_t *resp,
                        llm_stream_callback_t cb, void *ud)
{
    if (acc->count == 0)
        return 0;
    char *tc_json = provider_tool_json(acc);
    if (!tc_json)
        return 0;
    if (provider_emit_tool_frame(cb, ud, tc_json) != 0) {
        AIRY_FREE(tc_json);
        return 1;
    }
    if (resp && resp->choices && resp->choice_count > 0 && !resp->choices[0].tool_calls_json)
        resp->choices[0].tool_calls_json = tc_json;
    else
        AIRY_FREE(tc_json);
    return 0;
}

void provider_tool_free(provider_tool_acc_t *acc)
{
    for (size_t i = 0; i < acc->count; i++)
        AIRY_FREE(acc->slot[i].args);
    acc->count = 0;
}

void provider_stream_acc_init(provider_stream_acc_t *acc, llm_stream_callback_t cb, void *ud)
{
    __builtin_memset(acc, 0, sizeof(*acc));
    acc->user_cb = cb;
    acc->user_data = ud;
    acc->acc_content = (char *)AIRY_MALLOC(4096);
    if (acc->acc_content)
        acc->acc_cap = 4096;
    else
        acc->oom = 1;
}

int provider_stream_text_push(provider_stream_acc_t *acc, const char *text)
{
    if (!acc || !text)
        return 0;
    if (acc->cancelled)
        return 1;
    if (acc->oom || (acc->acc_cap > 0 && !acc->acc_content)) {
        acc->oom = 1;
        return 1;
    }
    if (acc->user_cb && acc->user_cb(text, acc->user_data) != 0) {
        acc->cancelled = 1;
        return 1;
    }
    char *grown = provider_buf_append(acc->acc_content, &acc->acc_cap, &acc->acc_len, text);
    if (grown)
        acc->acc_content = grown;
    else if (text[0]) {
        acc->oom = 1;
        return 1;
    }
    return 0;
}

/* 响应身份段：首个非空值胜出（后续帧重复携带同值），created 取首个非零。 */
static void ident_take(provider_stream_acc_t *acc, const cJSON *root)
{
    if (!acc->resp_id) {
        const cJSON *id = cJSON_GetObjectItem(root, "id");

        if (cJSON_IsString(id) && id->valuestring)
            acc->resp_id = AIRY_STRDUP(id->valuestring);
    }

    if (!acc->resp_model) {
        const cJSON *model = cJSON_GetObjectItem(root, "model");

        if (cJSON_IsString(model) && model->valuestring)
            acc->resp_model = AIRY_STRDUP(model->valuestring);
    }

    const cJSON *created = cJSON_GetObjectItem(root, "created");

    if (cJSON_IsNumber(created) && acc->resp_created == 0)
        acc->resp_created = (uint64_t)created->valuedouble;
}

/* delta 段：正文增量、推理增量、工具调用增量。推理轨迹与正文同流下发，
 * 每个增量立即作为 RS 'R' 控制帧转发，供 IPC 客户端实时展示思维链，同时
 * 累积用于流末装配（工具多轮回传）。端点不产 reasoning_content 时自然旁路。
 * 返回非 0 表示下游取消：本帧剩余字段不再转发与累积。 */
static int delta_take(provider_stream_acc_t *acc, const cJSON *delta)
{
    if (acc->cancelled)
        return 1;

    const cJSON *content = cJSON_GetObjectItem(delta, "content");

    if (cJSON_IsString(content) && content->valuestring &&
        provider_stream_text_push(acc, content->valuestring) != 0)
        return 1;

    const cJSON *reasoning = cJSON_GetObjectItem(delta, "reasoning_content");

    if (cJSON_IsString(reasoning) && reasoning->valuestring) {
        if (acc->user_cb &&
            provider_emit_reasoning_frame(acc->user_cb, acc->user_data, reasoning->valuestring) !=
                0) {
            acc->cancelled = 1;
            return 1;
        }
        char *grown = provider_buf_append(acc->acc_reasoning, &acc->acc_reasoning_cap,
                                          &acc->acc_reasoning_len, reasoning->valuestring);
        if (grown)
            acc->acc_reasoning = grown;
        else if (reasoning->valuestring[0]) {
            acc->oom = 1;
            return 1;
        }
    }

    provider_tool_delta(&acc->tools, delta);
    return 0;
}

/* 单条 choice：delta 段与 finish_reason。字面 "null" 视为未终结——部分
 * 端点在中间帧显式下发该字符串。 */
static int choice_take(provider_stream_acc_t *acc, const cJSON *choice)
{
    const cJSON *delta = cJSON_GetObjectItem(choice, "delta");

    if (delta && delta_take(acc, delta) != 0)
        return 1;

    const cJSON *fr = cJSON_GetObjectItem(choice, "finish_reason");

    if (cJSON_IsString(fr) && fr->valuestring && strcmp(fr->valuestring, "null") != 0) {
        AIRY_FREE(acc->finish_reason);
        acc->finish_reason = AIRY_STRDUP(llm_finish_reason_norm(fr->valuestring));
    }
    return 0;
}

int prov_stream_chunk(const char *json_line, void *userdata)
{
    provider_stream_acc_t *acc = (provider_stream_acc_t *)userdata;

    if (acc->cancelled)
        return 1;

    CJSON_PARSE_GUARD(root, json_line, { return 0; });

    ident_take(acc, root);

    const cJSON *choices = cJSON_GetObjectItem(root, "choices");

    if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0 &&
        choice_take(acc, cJSON_GetArrayItem(choices, 0)) != 0)
        return 1;

    /* Streaming usage: the final chunk (which carries no choices) attaches
     * the usage block when include_usage is declared. Last parse wins
     * (usage is most complete at stream end). */
    provider_usage_load(cJSON_GetObjectItem(root, "usage"), &acc->prompt_tokens,
                        &acc->completion_tokens, &acc->total_tokens,
                        &acc->reasoning_tokens, &acc->cached_tokens);
    provider_timings_load(cJSON_GetObjectItem(root, "timings"), &acc->timings);

    return 0;
}

llm_response_t *provider_stream_take(provider_stream_acc_t *acc)
{
    llm_response_t *resp = (llm_response_t *)AIRY_CALLOC(1, sizeof(llm_response_t));
    if (!resp) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    resp->id = acc->resp_id ? acc->resp_id : AIRY_STRDUP("");
    acc->resp_id = NULL;
    resp->model = acc->resp_model ? acc->resp_model : AIRY_STRDUP("unknown");
    acc->resp_model = NULL;
    resp->created = acc->resp_created;
    resp->choices = (llm_message_t *)AIRY_CALLOC(1, sizeof(llm_message_t));
    if (resp->choices) {
        resp->choice_count = 1;
        resp->choices[0].role = AIRY_STRDUP("assistant");
        resp->choices[0].content = acc->acc_content;
        acc->acc_content = NULL;
        resp->choices[0].reasoning_content = acc->acc_reasoning;
        acc->acc_reasoning = NULL;
    } else {
        resp->choice_count = 0;
    }
    /* C11：上游未落 finish_reason 时忠实留 NULL，交由流末完整性判定
     * 报告 NO_FINISH——伪造 "stop" 会把截断流洗白成自然终结。 */
    resp->finish_reason = acc->finish_reason;
    acc->finish_reason = NULL;
    resp->prompt_tokens = acc->prompt_tokens;
    resp->completion_tokens = acc->completion_tokens;
    resp->total_tokens = acc->total_tokens;
    resp->reasoning_tokens = acc->reasoning_tokens;
    resp->cached_tokens = acc->cached_tokens;
    resp->timings = acc->timings;
    return resp;
}

void provider_stream_acc_free(provider_stream_acc_t *acc)
{
    AIRY_FREE(acc->acc_content);
    AIRY_FREE(acc->acc_reasoning);
    AIRY_FREE(acc->resp_id);
    AIRY_FREE(acc->resp_model);
    AIRY_FREE(acc->finish_reason);
    provider_tool_free(&acc->tools);
}
