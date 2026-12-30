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
 *
 * 落在 metrics/ 子域而非 src 根：五件套约定 src 根只允许一个私有头
 * （gateway_d_internal.h），度量是独立域，契约随实现同目录。
 */

#ifndef GATEWAY_D_GW_METRICS_H
#define GATEWAY_D_GW_METRICS_H

#include <stddef.h>
#include <stdint.h>

#include "atomic_compat.h"
#include "gateway_internal.h"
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

/** @brief 初始化原子量；min_ms 以 UINT64_MAX 起算，避免被首个样本永久压低。 */
void gw_metrics_init(gw_metrics_t *metrics);

/** @brief 在记录点上包一层处理器调用（进入/离开各记一次），透传返回值。 */
char *gw_metrics_run(gw_metrics_t *metrics, gateway_service_handler_t handler,
                     void *data, void *request);

/** @brief 把原子量折算进 airy_svc_stats_t（get_stats 的唯一数据源）。 */
void gw_metrics_fill(gw_metrics_t *metrics, airy_svc_stats_t *stats);

/** @brief HTTP /health 探针：复用服务健康判定，返回 1 健康 / 0 不健康。 */
int gw_health_probe(void *data, char *detail, size_t cap);

/** @brief HTTP 统计探针：导出服务统计快照，成功返回 0。 */
int gw_stats_probe(void *data, gateway_stats_snapshot_t *out);

#endif /* GATEWAY_D_GW_METRICS_H */
