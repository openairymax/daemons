// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gateway_mcp_jsonrpc.c
 * @brief MCP 服务端的 JSON-RPC 2.0 信封与结果塑造实现。
 *
 * 自 gateway_mcp_server.c 拆出（G24 单文件体量）。此处只做「对象 → JSON
 * 文本」的固定形状，不含任何方法语义：方法增删不应引起本文件改动。
 */

#include "gateway_mcp_jsonrpc.h"

#include "gateway_jsonpick.h"

#include <stdio.h>

char *gw_mcp_envelope(const char *rid, const char *key, cJSON *body)
{
    if (!body)
        return NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(body);
        return NULL;
    }
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON *id = rid ? cJSON_Parse(rid) : NULL;
    cJSON_AddItemToObject(root, "id", id ? id : cJSON_CreateNull());
    cJSON_AddItemToObject(root, key, body);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

cJSON *gw_mcp_text(const char *text, int is_error)
{
    cJSON *result = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    if (!result || !arr || !item) {
        cJSON_Delete(result);
        cJSON_Delete(arr);
        cJSON_Delete(item);
        return NULL;
    }
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text ? text : "");
    cJSON_AddItemToArray(arr, item);
    cJSON_AddItemToObject(result, "content", arr);
    if (is_error)
        cJSON_AddBoolToObject(result, "isError", 1);
    return result;
}

/* exec_fn 交回的是 JSON 字符串字面量；取出真实文本后按字符串序列化，
 * 避免把未转义内容直接拼进 "text":%s。 */
cJSON *gw_mcp_result(const char *raw, int is_error)
{
    const char *text = raw;
    cJSON *parsed = raw ? cJSON_Parse(raw) : NULL;
    if (cJSON_IsString(parsed))
        text = parsed->valuestring;
    cJSON *result = gw_mcp_text(text, is_error);
    cJSON_Delete(parsed);
    return result;
}

char *gw_mcp_rpc_ok(const char *rid, const char *result_json)
{
    return gw_fmt_alloc("{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":%s}", rid, result_json);
}

char *gw_mcp_no_tool(const char *rid, const char *tool_name)
{
    char msg[160];
    snprintf(msg, sizeof(msg), "Tool not found: %.100s", tool_name ? tool_name : "");
    cJSON *err = cJSON_CreateObject();
    if (!err)
        return NULL;
    cJSON_AddNumberToObject(err, "code", -32601);
    cJSON_AddStringToObject(err, "message", msg);
    return gw_mcp_envelope(rid, "error", err);
}
