// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#include "airy_memory.h"
#include "error.h"
/**
 * @file response.c
 * @brief Response serialization implementation.
 */

#include "response.h"

/* B16-S2：本文件属 rpc 域（src 顶层），消费发布 API llm_response_free 合法；
 * providers/ 与 router/ 内层则一律走 provider.h 的域内析构器。 */
#include "llm_service.h"

/* CJSON_PARSE_GUARD / CJSON_AUTO_FREE 来自 cjson_helpers.h（response.h
 * 已引入 <cjson/cJSON.h>，本头依赖 AIRY_HAS_CJSON）。 */
#include <cjson_helpers.h>

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* usage 段：顶层 token 字段（兼容既有消费方）+ 嵌套 usage 对象
 * （OpenAI chat.completions 形状，gateway 与适配器均读此节点）。 */
static void usage_add(cJSON *root, const llm_response_t *resp)
{
    cJSON_AddNumberToObject(root, "prompt_tokens", resp->prompt_tokens);
    cJSON_AddNumberToObject(root, "completion_tokens", resp->completion_tokens);
    cJSON_AddNumberToObject(root, "total_tokens", resp->total_tokens);
    cJSON_AddNumberToObject(root, "reasoning_tokens", resp->reasoning_tokens);
    cJSON_AddNumberToObject(root, "cached_tokens", resp->cached_tokens);

    cJSON *usage = cJSON_CreateObject();
    if (!usage)
        return;
    cJSON_AddNumberToObject(usage, "prompt_tokens", resp->prompt_tokens);
    cJSON_AddNumberToObject(usage, "completion_tokens", resp->completion_tokens);
    cJSON_AddNumberToObject(usage, "total_tokens", resp->total_tokens);
    cJSON_AddNumberToObject(usage, "reasoning_tokens", resp->reasoning_tokens);
    cJSON_AddNumberToObject(usage, "cached_tokens", resp->cached_tokens);
    cJSON_AddItemToObject(root, "usage", usage);
}

/* timings 嵌套回显（G47 分列）：端点未上报时整段缺席，不给非 llama.cpp
 * 端点制造全零噪声。 */
static void timings_add(cJSON *root, const llm_response_t *resp)
{
    if (!resp->timings.prefill_tokens && !resp->timings.decode_tokens &&
        !resp->timings.kv_cache_tokens && !resp->timings.prefill_ms && !resp->timings.decode_ms)
        return;

    cJSON *tm = cJSON_CreateObject();
    if (!tm)
        return;
    cJSON_AddNumberToObject(tm, "prefill_tokens", resp->timings.prefill_tokens);
    cJSON_AddNumberToObject(tm, "decode_tokens", resp->timings.decode_tokens);
    cJSON_AddNumberToObject(tm, "kv_cache_tokens", resp->timings.kv_cache_tokens);
    cJSON_AddNumberToObject(tm, "prefill_ms", resp->timings.prefill_ms);
    cJSON_AddNumberToObject(tm, "decode_ms", resp->timings.decode_ms);
    cJSON_AddItemToObject(root, "timings", tm);
}

/* D2-9 容量回显：未探测端点（云族）整段缺席，不制造全零噪声。 */
static void cap_add(cJSON *root, const llm_response_t *resp)
{
    if (!resp->context_window && !resp->total_slots)
        return;

    cJSON *cap = cJSON_CreateObject();
    if (!cap)
        return;
    cJSON_AddNumberToObject(cap, "context_window", resp->context_window);
    cJSON_AddNumberToObject(cap, "total_slots", resp->total_slots);
    cJSON_AddItemToObject(root, "capacity", cap);
}

/* 单条 choice：工具轮无文本时 content 输出 null 以保持往返无损；
 * 其余情况为字符串（含空串）。reasoning_content 与 tool_calls 按存在性附带。 */
static cJSON *choice_build(const llm_message_t *msg)
{
    cJSON *choice = cJSON_CreateObject();
    if (!choice)
        return NULL;

    cJSON_AddStringToObject(choice, "role", msg->role);
    if (msg->content)
        cJSON_AddStringToObject(choice, "content", msg->content);
    else if (msg->tool_calls_json && msg->tool_calls_json[0])
        cJSON_AddNullToObject(choice, "content");
    else
        cJSON_AddStringToObject(choice, "content", "");

    if (msg->reasoning_content && msg->reasoning_content[0])
        cJSON_AddStringToObject(choice, "reasoning_content", msg->reasoning_content);

    if (msg->tool_calls_json && msg->tool_calls_json[0]) {
        CJSON_PARSE_GUARD(tc, msg->tool_calls_json, {});
        if (cJSON_IsArray(tc))
            cJSON_AddItemToObject(choice, "tool_calls", cJSON_Duplicate(tc, 1));
    }
    return choice;
}

/* 流式终帧 'U' 的帧体。字段面沿用 flat usage 形状（客户端既有契约，不加
 * 嵌套 usage），可选段直接复用 timings_add / cap_add——此前 'U' 帧是手搓
 * snprintf，与非流式各走一条序列化通道，timings 只补了 cJSON 那条，流式
 * 终帧便一直缺分项耗时。 */
char *resp_usage_json(const llm_response_t *resp)
{
    if (!resp)
        return NULL;

    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;

    cJSON_AddNumberToObject(root, "prompt_tokens", resp->prompt_tokens);
    cJSON_AddNumberToObject(root, "completion_tokens", resp->completion_tokens);
    cJSON_AddNumberToObject(root, "total_tokens", resp->total_tokens);
    cJSON_AddNumberToObject(root, "reasoning_tokens", resp->reasoning_tokens);
    cJSON_AddNumberToObject(root, "cached_tokens", resp->cached_tokens);
    cJSON_AddNumberToObject(root, "cost_usd", resp->cost_usd);
    if (resp->finish_reason)
        cJSON_AddStringToObject(root, "finish_reason", resp->finish_reason);
    timings_add(root, resp);
    cap_add(root, resp);
    if (resp->input_truncated) {
        cJSON_AddBoolToObject(root, "input_truncated", true);
        cJSON_AddNumberToObject(root, "input_dropped_messages", resp->input_dropped_messages);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

char *response_to_json(const llm_response_t *resp)
{
    if (!resp) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    if (resp->id)
        cJSON_AddStringToObject(root, "id", resp->id);
    if (resp->model)
        cJSON_AddStringToObject(root, "model", resp->model);
    cJSON_AddNumberToObject(root, "created", (double)resp->created);

    usage_add(root, resp);
    cJSON_AddNumberToObject(root, "cost_usd", resp->cost_usd);
    timings_add(root, resp);

    if (resp->finish_reason)
        cJSON_AddStringToObject(root, "finish_reason", resp->finish_reason);
    /* P1-12：截断事实在 wire 面显式化。字段仅在截断时出现（timings/capacity
     * 同风格，完备回答零噪声）；机制只报告事实，处置归调用方策略侧。 */
    if (llm_finish_is_truncated(resp->finish_reason))
        cJSON_AddBoolToObject(root, "truncated", true);
    /* 输入侧裁剪与输出截断分账：前者丢的是历史消息，后者是生成上限。 */
    if (resp->input_truncated) {
        cJSON_AddBoolToObject(root, "input_truncated", true);
        cJSON_AddNumberToObject(root, "input_dropped_messages", resp->input_dropped_messages);
    }

    cap_add(root, resp);

    cJSON *choices = cJSON_CreateArray();
    for (size_t i = 0; i < resp->choice_count; ++i) {
        cJSON *choice = choice_build(&resp->choices[i]);
        if (choice)
            cJSON_AddItemToArray(choices, choice);
    }
    cJSON_AddItemToObject(root, "choices", choices);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

/* 取值器把「找键 → 类型校验 → 赋值」收敛成一行调用；不属于目标类型的字段
 * 保持原值（调用点字段初值为 NULL），与逐个 GetObjectItem 的旧行为一致。 */
static char *json_dup_str(cJSON *obj, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    return (cJSON_IsString(v) && v->valuestring) ? AIRY_STRDUP(v->valuestring) : NULL;
}

static void json_take_u32(cJSON *obj, const char *key, uint32_t *dst)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(v))
        *dst = (uint32_t)v->valuedouble;
}

static void json_take_u64(cJSON *obj, const char *key, uint64_t *dst)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(v))
        *dst = (uint64_t)v->valuedouble;
}

static void json_take_f64(cJSON *obj, const char *key, double *dst)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(v))
        *dst = v->valuedouble;
}

/* 嵌套 usage 块覆盖顶层同名计数：部分端点两处都发，嵌套的更准确。 */
static void resp_take_usage(cJSON *root, llm_response_t *resp)
{
    cJSON *usage = cJSON_GetObjectItem(root, "usage");
    if (!cJSON_IsObject(usage))
        return;
    json_take_u32(usage, "prompt_tokens", &resp->prompt_tokens);
    json_take_u32(usage, "completion_tokens", &resp->completion_tokens);
    json_take_u32(usage, "total_tokens", &resp->total_tokens);
    json_take_u32(usage, "reasoning_tokens", &resp->reasoning_tokens);
    json_take_u32(usage, "cached_tokens", &resp->cached_tokens);
}

/* timings 嵌套段回读：段缺席保持零值（与序列化侧整段缺席语义对偶）。 */
static void resp_take_timings(cJSON *root, llm_response_t *resp)
{
    cJSON *tm = cJSON_GetObjectItem(root, "timings");
    if (!cJSON_IsObject(tm))
        return;
    json_take_u32(tm, "prefill_tokens", &resp->timings.prefill_tokens);
    json_take_u32(tm, "decode_tokens", &resp->timings.decode_tokens);
    json_take_u32(tm, "kv_cache_tokens", &resp->timings.kv_cache_tokens);
    json_take_f64(tm, "prefill_ms", &resp->timings.prefill_ms);
    json_take_f64(tm, "decode_ms", &resp->timings.decode_ms);
}

static int resp_take_choice(cJSON *choice, llm_message_t *out)
{
    out->role = json_dup_str(choice, "role");
    out->content = json_dup_str(choice, "content");
    out->reasoning_content = json_dup_str(choice, "reasoning_content");
    cJSON *tc = cJSON_GetObjectItem(choice, "tool_calls");
    if (!cJSON_IsArray(tc) || cJSON_GetArraySize(tc) == 0)
        return 0;
    out->tool_calls_json = cJSON_PrintUnformatted(tc);
    return out->tool_calls_json ? 0 : -1;
}

static int resp_take_choices(cJSON *root, llm_response_t *resp)
{
    cJSON *arr = cJSON_GetObjectItem(root, "choices");
    if (!cJSON_IsArray(arr))
        return 0;
    resp->choice_count = cJSON_GetArraySize(arr);
    resp->choices = AIRY_CALLOC(resp->choice_count, sizeof(llm_message_t));
    if (!resp->choices)
        return -1;
    for (size_t i = 0; i < resp->choice_count; ++i) {
        if (resp_take_choice(cJSON_GetArrayItem(arr, i), &resp->choices[i]) != 0)
            return -1;
    }
    return 0;
}

static int msg_has_text(const char *text)
{
    if (!text)
        return 0;
    for (; *text; ++text) {
        if (!isspace((unsigned char)*text))
            return 1;
    }
    return 0;
}

int llm_resp_usable(const llm_response_t *resp)
{
    if (!resp || !resp->choices || resp->choice_count == 0)
        return 0;

    const llm_message_t *msg = &resp->choices[0];
    if (msg_has_text(msg->content))
        return 1;
    if (msg->tool_calls_json && msg->tool_calls_json[0] &&
        strcmp(msg->tool_calls_json, "null") != 0)
        return 1;
    return 0;
}

llm_response_t *response_from_json(const char *json)
{
    if (!json) {
        AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed");
    }

    CJSON_PARSE_GUARD(root, json, { AIRY_ERROR_NULL(AIRY_ERR_UNKNOWN, "validation failed"); });

    llm_response_t *resp = AIRY_CALLOC(1, sizeof(llm_response_t));
    if (!resp) {

        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    resp->id = json_dup_str(root, "id");
    resp->model = json_dup_str(root, "model");
    json_take_u64(root, "created", &resp->created);
    json_take_u32(root, "prompt_tokens", &resp->prompt_tokens);
    json_take_u32(root, "completion_tokens", &resp->completion_tokens);
    json_take_u32(root, "total_tokens", &resp->total_tokens);
    resp_take_usage(root, resp);
    resp_take_timings(root, resp);

    /* 兼容顶层 reasoning_tokens / cached_tokens 字段（部分端点直出顶层非嵌套） */
    if (resp->reasoning_tokens == 0)
        json_take_u32(root, "reasoning_tokens", &resp->reasoning_tokens);
    if (resp->cached_tokens == 0)
        json_take_u32(root, "cached_tokens", &resp->cached_tokens);

    json_take_f64(root, "cost_usd", &resp->cost_usd);
    resp->finish_reason = json_dup_str(root, "finish_reason");

    if (resp_take_choices(root, resp) != 0) {
        llm_response_free(resp);
        return NULL;
    }

    return resp;
}
