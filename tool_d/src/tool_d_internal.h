/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file tool_d_internal.h
 * @brief tool_d 守护进程各编译单元共享的内部声明
 *        （svc.c / tool_rpc.c）。
 * @details RPC 方法入口（m_*）与生命周期钩子声明在生成的
 *          svc_tool_d.h（L3 SSoT）；本头仅承载 daemon 全局 tool 服务
 *          句柄。仅限 tool_d 守护进程编译单元使用。
 */

#ifndef AIRY_RT_DAEMON_TOOL_D_INTERNAL_H
#define AIRY_RT_DAEMON_TOOL_D_INTERNAL_H

#include "job/tool_job.h"
#include "tool_service.h"
#include <cjson/cJSON.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Daemon-wide tool service handle (owned/lifecycled in svc.c,
 * referenced by the JSON-RPC handlers). */
extern tool_service_t *g_service;

/* C-11 作业句柄存储（svc.c 创建/回收；tool_rpc.c 的 submit/poll/cancel
 * 消费）。执行仍走 tool_service_execute，作业只负责排队与结果寄存。 */
extern tooljob_t *g_jobs;

/* 执行面 worker 数（svc.c 自 config daemon.max_workers 提取；0 = 未配置，
 * executor_pool 按内置默认起池。service.c 建 executor 时消费）。 */
extern int g_tool_max_workers;

/* g_service 未就绪是全部 tool.* 方法共有的失败前置，收敛为单一出口。 */
#define TOOLRPC_REQUIRE_SERVICE(fd, id)                                        \
    do {                                                                       \
        if (!g_service) {                                                      \
            JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR,                     \
                               "Tool service not ready", id);                  \
            return;                                                            \
        }                                                                      \
    } while (0)

/* 作业存储未就绪与 g_service 同属「能力缺失」，统一返回内部错误。 */
#define TOOLRPC_REQUIRE_JOBS(fd, id)                                           \
    do {                                                                       \
        if (!g_jobs) {                                                         \
            JSONRPC_SEND_ERROR(fd, JSONRPC_INTERNAL_ERROR,                     \
                               "Job store not ready", id);                     \
            return;                                                            \
        }                                                                      \
    } while (0)

/* 线上主体不得冒用保留主体：tool_d 一律视作匿名；external 仅在 gateway
 * 转发凭据有效时认可，否则回落匿名，交静态 ACL fail-closed 拒绝。 */
const char *toolrpc_subject(const cJSON *params, const char *agent_id);

/* gateway 转发凭据有效（管理面方法据此拒绝本机其它进程直连）。 */
int toolrpc_gw_ok(const cJSON *params);

#define TOOLRPC_REQUIRE_GW(params, fd, id)                                     \
    do {                                                                       \
        if (!toolrpc_gw_ok(params)) {                                    \
            SVC_LOG_WARN("tool rpc: untrusted caller rejected");               \
            JSONRPC_SEND_ERROR(fd, JSONRPC_AUTH_FAILED,                        \
                               "Permission denied: untrusted caller", id);     \
            return;                                                            \
        }                                                                      \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DAEMON_TOOL_D_INTERNAL_H */
