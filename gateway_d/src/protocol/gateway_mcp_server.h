/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

#ifndef AIRY_RT_GATEWAY_MCP_SERVER_H
#define AIRY_RT_GATEWAY_MCP_SERVER_H

#include "gateway_proto_types.h"
/* AIRYRT_VERSION 经 agentrt 顶层 add_compile_definitions 注入，无头可依 */

#include "airy_abi.h"

AIRY_ABI_BEGIN

typedef struct gw_mcp_server gw_mcp_server_t;

typedef struct {
    char server_name[128];
    char server_version[32];
    uint32_t capabilities;
    uint32_t default_timeout_ms;
    bool enable_progress;
    bool enable_cancellation;
    bool enable_sampling;
} gw_mcp_server_config_t;

/* 能力位按实际方法表如实声明：tools（list/call）、resources（list/read）
 * 与 prompts（list）三族有路由，logging/sampling/experimental 均无，
 * 故置 0x07 而非 0x3F。 */
#define GW_MCP_SERVER_CONFIG_DEFAULTS  \
    {.server_name = "agentrt-gateway", \
     .server_version = AIRYRT_VERSION,  \
     .capabilities = 0x07,             \
     .default_timeout_ms = 30000,      \
     .enable_progress = true,          \
     .enable_cancellation = true,      \
     .enable_sampling = true}

typedef int (*gw_mcp_tool_exec_fn)(const char *tool_name, const char *arguments_json,
                                   char **result_json, void *user_data);

typedef int (*gw_mcp_resource_read_fn)(const char *uri, char **content, char **mime_type,
                                       void *user_data);

gw_mcp_server_t *gw_mcp_server_create(const gw_mcp_server_config_t *config);
void gw_mcp_server_destroy(gw_mcp_server_t *server);

int gw_mcp_server_init(gw_mcp_server_t *server);
int gw_mcp_server_shutdown(gw_mcp_server_t *server);

int gw_mcp_server_register_tool(gw_mcp_server_t *server, const char *name, const char *description,
                                const char *input_schema_json, gw_mcp_tool_exec_fn exec_fn,
                                void *user_data);
int gw_mcp_server_register_prompt(gw_mcp_server_t *server, const char *name,
                                  const char *description);

gw_proto_request_handler_t gw_mcp_server_get_handler(gw_mcp_server_t *server);
void *gw_mcp_server_get_handler_data(gw_mcp_server_t *server);

AIRY_ABI_END

#endif
