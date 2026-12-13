// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gw_metrics.h
 * @brief 网关请求度量：并发、时延与成败计数的唯一记录点。
 *
 * O-68 只记了请求数与失败数，get_stats 的 avg_time_ms/current_concurrent
 * 没有任何写点，读到的恒为初值；而这两个值正是健康检查与上层编排的判据
 * 输入。度量在此收口：所有传输绑定同一个包装器，进入/离开各记一次，统计
 * 面与运行态同源。字段用原子量，读侧无锁。
 */

#ifndef GATEWAY_D_GW_METRICS_H
#define GATEWAY_D_GW_METRICS_H

#include <stdint.h>

#include "atomic_compat.h"
#include "gateway_service.h"

typedef struct {
    atomic_uint_fast64_t total;
    atomic_uint_fast64_t failed;
    atomic_uint_fast64_t inflight;
    atomic_uint_fast64_t peak;
    atomic_uint_fast64_t total_ms;
    atomic_uint_fast64_t min_ms;
    atomic_uint_fast64_t max_ms;
} gw_metrics_t;

void gw_metrics_init(gw_metrics_t *metrics);
char *gw_metrics_run(gw_metrics_t *metrics, gateway_service_handler_t handler,
                     void *data, void *request);
void gw_metrics_fill(gw_metrics_t *metrics, airy_svc_stats_t *stats);

#endif /* GATEWAY_D_GW_METRICS_H */
