/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_rpc_auth.c
 * @brief tool_d RPC 调用端点身份判定（B4-12）：保留主体 external 仅认可
 *        gateway 签名转发；本机其它进程自报 external 一律回落匿名。
 */

#include "tool_d_internal.h"

#include "daemon_rpc_auth.h"

#include <string.h>

#define GW_TOK_FIELD "_gw_tok"

int toolrpc_gw_ok(const cJSON *params)
{
    const cJSON *it;

    if (!cJSON_IsObject(params))
        return 0;
    it = cJSON_GetObjectItemCaseSensitive(params, GW_TOK_FIELD);
    return (cJSON_IsString(it) && daemon_gw_tok_ok(it->valuestring)) ? 1 : 0;
}

const char *toolrpc_subject(const cJSON *params, const char *agent_id)
{
    if (!agent_id || !agent_id[0] || strcmp(agent_id, "tool_d") == 0)
        return "anonymous";
    if (strcmp(agent_id, "external") == 0 && !toolrpc_gw_ok(params))
        return "anonymous";
    return agent_id;
}
