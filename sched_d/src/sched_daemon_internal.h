/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file sched_daemon_internal.h
 * @brief Internal shared declarations of the sched_d daemon translation
 *        units (svc.c / sched_rpc_handlers.c / sched_dispatch.c).
 * @details RPC method entry points (m_*) and the daemon
 *          lifecycle hooks are declared in the generated svc_sched_d.h
 *          (L3 SSoT); this header only carries the daemon-wide service
 *          handle and the agent_d dispatch executor. For use only by the
 *          sched_d daemon translation units.
 */

#ifndef AIRY_RT_SCHED_DAEMON_INTERNAL_H
#define AIRY_RT_SCHED_DAEMON_INTERNAL_H

#include "service/scheduler_service.h"

/* Daemon-wide scheduler service handle (owned/lifecycled in svc.c,
 * referenced by the JSON-RPC handlers). */
extern sched_service_t *g_service;

/* Task-execution callback (defined in sched_dispatch.c, injected by
 * svc.c via sched_service_set_executor) */
int sched_dispatch_executor(const char *agent_id, const char *task_description,
                            const char *workspace_dir, const char *request_id,
                            uint32_t timeout_ms, char **out_output);

/* Cancellation down-probe (sched_dispatch.c, injected via set_cancel_hook). */
int sched_dispatch_cancel(const char *request_id);

/* 单次派发的剩余预算（ms）。仅 sched_dispatch.c 生产路径与 P1-14 白盒用例
 * 使用；用例通过 --wrap 注入墙钟跳变，验证预算只认单调时钟。 */
uint32_t sched_disp_left(uint32_t budget_ms, uint64_t t0);

#endif /* AIRY_RT_SCHED_DAEMON_INTERNAL_H */
