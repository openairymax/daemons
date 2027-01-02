// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_mcp_escape.c
 * @brief MCP 结果文本转义回归（0.1.21 §45.23 P1-12）。
 *
 * 工具执行结果曾被直接拼进 "text":%s。执行面返回纯文本（非 JSON）时，
 * 含引号或换行的输出会破坏整个 JSON-RPC 响应。本用例让工具回传带引号
 * 与换行的纯文本，断言响应可被 cJSON 解析且文本逐字一致；旧实现产出
 * 非法 JSON，解析失败即为红。
 */

#include "protocol/gateway_mcp_server.h"

#include "airy_memory.h"
#include "cjson/cJSON.h"
#include "error.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char *g_plain = "he said \"hi\"\nline2\tend";

static int echo_plain(const char *tool_name, const char *arguments_json, char **result_json,
                      void *user_data)
{
    (void)tool_name;
    (void)arguments_json;
    (void)user_data;
    *result_json = AIRY_STRDUP(g_plain);
    return *result_json ? AIRY_SUCCESS : AIRY_ERR_OUT_OF_MEMORY;
}

static char *call(const gw_proto_request_handler_t handler, void *data, const char *method,
                  const char *body, int *out_rc)
{
    char *resp = NULL;
    int rc = handler(method, "/mcp", body, &resp, data);
    if (out_rc)
        *out_rc = rc;
    /* 错误路径（工具未找到）同样必须产出可解析信封，rc 非零但 resp 非空。 */
    assert(resp != NULL);
    return resp;
}

int main(void)
{
    gw_mcp_server_config_t cfg = GW_MCP_SERVER_CONFIG_DEFAULTS;
    gw_mcp_server_t *server = gw_mcp_server_create(&cfg);
    assert(server != NULL);
    assert(gw_mcp_server_init(server) == 0);

    assert(gw_mcp_server_register_tool(server, "echo", "echo plain text",
                                       "{\"type\":\"object\"}", echo_plain, NULL) == 0);

    gw_proto_request_handler_t handler = gw_mcp_server_get_handler(server);
    void *data = gw_mcp_server_get_handler_data(server);
    assert(handler != NULL && data != NULL);

    /* 1. 纯文本结果必须被转义成合法 JSON 字符串。 */
    int rc1 = -1;
    char *resp = call(handler, data, "tools/call",
                      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"echo\",\"arguments\":{}}}",
                      &rc1);
    assert(rc1 == AIRY_SUCCESS);
    cJSON *root = cJSON_Parse(resp);
    assert(root != NULL);
    cJSON *result = cJSON_GetObjectItem(root, "result");
    cJSON *content = cJSON_GetObjectItem(result, "content");
    cJSON *item = cJSON_GetArrayItem(content, 0);
    cJSON *text = cJSON_GetObjectItem(item, "text");
    assert(cJSON_IsString(text));
    assert(strcmp(text->valuestring, g_plain) == 0);
    cJSON_Delete(root);
    AIRY_FREE(resp);

    /* 2. 未注册工具名的错误信封同样不得被引号撕裂。 */
    int rc2 = 0;
    resp = call(handler, data, "tools/call",
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"a\\\"b\",\"arguments\":{}}}",
                &rc2);
    assert(rc2 != AIRY_SUCCESS);
    root = cJSON_Parse(resp);
    assert(root != NULL);
    cJSON *err = cJSON_GetObjectItem(root, "error");
    cJSON *msg = cJSON_GetObjectItem(err, "message");
    assert(cJSON_IsString(msg));
    assert(strstr(msg->valuestring, "Tool not found") != NULL);
    cJSON_Delete(root);
    AIRY_FREE(resp);

    /* 3. prompts/list 必须按注册表返回模板，且空描述不产生非法 JSON。 */
    assert(gw_mcp_server_register_prompt(server, "review", "code review prompt") == 0);
    assert(gw_mcp_server_register_prompt(server, "empty", NULL) == 0);
    int rc3 = -1;
    resp = call(handler, data, "prompts/list",
                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"prompts/list\",\"params\":{}}", &rc3);
    assert(rc3 == AIRY_SUCCESS);
    root = cJSON_Parse(resp);
    assert(root != NULL);
    cJSON *prompts = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "result"), "prompts");
    assert(cJSON_IsArray(prompts) && cJSON_GetArraySize(prompts) == 2);
    cJSON *first = cJSON_GetArrayItem(prompts, 0);
    assert(strcmp(cJSON_GetObjectItem(first, "name")->valuestring, "review") == 0);
    assert(strcmp(cJSON_GetObjectItem(first, "description")->valuestring,
                  "code review prompt") == 0);
    cJSON_Delete(root);
    AIRY_FREE(resp);

    gw_mcp_server_destroy(server);
    printf("mcp result escaping: PASSED\n");
    return 0;
}
