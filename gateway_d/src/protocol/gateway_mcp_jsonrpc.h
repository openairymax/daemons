// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gateway_mcp_jsonrpc.h
 * @brief MCP 服务端的 JSON-RPC 2.0 信封与结果塑造。
 *
 * 与 gw_mcp_server.c 分离：服务端随「暴露哪些方法」变化，本域随「回执
 * 长什么形状」变化。信封、错误码、text content 的字段集是一份协议契约，
 * 改它必须同时看客户端与本域，而不必通读工具/资源表。
 */

#ifndef GATEWAY_MCP_JSONRPC_H
#define GATEWAY_MCP_JSONRPC_H

#include <cjson/cJSON.h>

/* body 由调用方构造并交出所有权；返回堆上 JSON 文本，调用方 free。 */
char *gw_mcp_envelope(const char *rid, const char *key, cJSON *body);
cJSON *gw_mcp_text(const char *text, int is_error);
cJSON *gw_mcp_result(const char *raw, int is_error);
char *gw_mcp_rpc_ok(const char *rid, const char *result_json);
char *gw_mcp_no_tool(const char *rid, const char *tool_name);

#endif /* GATEWAY_MCP_JSONRPC_H */
