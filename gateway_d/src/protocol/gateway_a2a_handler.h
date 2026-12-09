/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

#ifndef AIRY_GATEWAY_A2A_HANDLER_H
#define AIRY_GATEWAY_A2A_HANDLER_H

#include "gateway_proto_types.h"

#include "airy_abi.h"

AIRY_ABI_BEGIN

typedef struct gw_a2a_handler gw_a2a_handler_t;

typedef struct {
    char agent_name[128];
    char agent_version[32];
    char agent_url[512];
    uint32_t capabilities;
    uint32_t default_timeout_ms;
} gw_a2a_handler_config_t;

/* 默认 agent card：agent_url 为对外广告地址（策略面契约），非网关内部
 * 监听口——TCP 监听口是 SSoT AIRY_PORT_GATEWAY_HTTP（私有带）；对外
 * 映射 8080:2027 由部署层固定，故此处保留公网侧 8080 不复刻监听口。 */
/* 能力位按实际路由如实声明：本网关只提供 agent-card 与 tasks/send
 * （task/delegate）同步执行，无流式、推送、协商、多轮与状态迁移端点，
 * 故仅置 taskExecution（bit0）。0x3F 会把未实现的能力广告给对端。 */
#define GW_A2A_HANDLER_CONFIG_DEFAULTS         \
    {.agent_name = "agentrt-a2a",              \
     .agent_version = "0.3.0",                 \
     .agent_url = "http://localhost:8080/a2a", \
     .capabilities = 0x01,                     \
     .default_timeout_ms = 60000}

typedef int (*gw_a2a_task_exec_fn)(const char *task_id, const char *task_type,
                                   const char *input_json, char **output_json, void *user_data);

gw_a2a_handler_t *gw_a2a_handler_create(const gw_a2a_handler_config_t *config);
void gw_a2a_handler_destroy(gw_a2a_handler_t *handler);

int gw_a2a_handler_init(gw_a2a_handler_t *handler);
int gw_a2a_handler_shutdown(gw_a2a_handler_t *handler);

int gw_a2a_handler_register_task_type(gw_a2a_handler_t *handler, const char *task_type,
                                      gw_a2a_task_exec_fn exec_fn, void *user_data);

gw_proto_request_handler_t gw_a2a_handler_get_handler(gw_a2a_handler_t *handler);
void *gw_a2a_handler_get_handler_data(gw_a2a_handler_t *handler);

AIRY_ABI_END

#endif
